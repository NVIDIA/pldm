/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION &
 * AFFILIATES. All rights reserved. SPDX-License-Identifier: Apache-2.0
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/**
 * The NST rules and the knob bridge of pldmd (producer contract v3):
 *
 *  - the rule naming a catalog row from the PDR entity type and the
 *    auxiliary name (one address per constant, the module's key), the knob
 *    rule, the completion-code mapping;
 *  - the feed record carries the two facts: a sensor given its facts hands
 *    them to nvidia-tal on every reading, one without them hands none;
 *  - the CPU power knob's Apply writes the effecter and reports the
 *    outcome (Ok, the terminus completion code, InvalidValue without a
 *    write, Failed), fails after the effecter is gone, keeps the effecter
 *    alive while its write is in flight, and the poster handed to the
 *    module runs jobs on the event loop.
 *
 * Registration, binding and withdrawal are the nvidia-tal module's and are
 * tested there (lib/nst/test/nst_module_test.cpp).
 */

#include "libpldm/base.h"
#include "libpldm/entity.h"
#include "libpldm/platform.h"

#include "common/instance_id.hpp"
#include "common/shared_mem_manager.hpp"
#include "common/types.hpp"
#include "errors.hpp"
#include "mock_terminus_manager.hpp"
#include "platform-mc/nst_rule.hpp"
#include "platform-mc/numeric_effecter.hpp"
#include "platform-mc/numeric_effecter_power_cap.hpp"
#include "platform-mc/numeric_sensor.hpp"
#include "requester/handler.hpp"
#include "test/test_instance_id.hpp"

#include <nst/definitions.hpp>
#include <sdeventplus/event.hpp>

#include <chrono>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace pldm::platform_mc;
using namespace std::chrono_literals;

namespace
{

constexpr pldm::tid_t kTid = 0x21;
constexpr auto kUuid = "c0c0c0c0-0000-4000-8000-000000000001";
/** the NST identity: the CPU position text, not the UUID (19 Nov 2026) */
constexpr auto kIdentity = "CPU_0";
constexpr auto kInventoryPath =
    "/xyz/openbmc_project/inventory/system/chassis/chassis0";

std::shared_ptr<pldm_numeric_sensor_value_pdr> makeNumericSensorPdr(
    uint16_t sensorId, uint16_t entityType, uint8_t baseUnit)
{
    auto pdr = std::make_shared<pldm_numeric_sensor_value_pdr>();
    pdr->sensor_id = sensorId;
    pdr->entity_type = entityType;
    pdr->entity_instance_num = 1;
    pdr->container_id = 1;
    pdr->base_unit = baseUnit;
    pdr->unit_modifier = 0;
    pdr->sensor_data_size = PLDM_SENSOR_DATA_SIZE_UINT8;
    pdr->resolution = 1.0f;
    pdr->offset = 0.0f;
    pdr->update_interval = 1.0f;
    pdr->max_readable.value_u8 = 200;
    pdr->min_readable.value_u8 = 0;
    pdr->hysteresis.value_u8 = 0;
    pdr->range_field_format = PLDM_RANGE_FIELD_FORMAT_UINT8;
    pdr->supported_thresholds.byte = 0;
    pdr->range_field_support.byte = 0;
    return pdr;
}

std::shared_ptr<pldm_numeric_effecter_value_pdr> makeWattEffecterPdr(
    uint16_t effecterId)
{
    auto pdr = std::make_shared<pldm_numeric_effecter_value_pdr>();
    pdr->effecter_id = effecterId;
    pdr->entity_type = PLDM_ENTITY_PROC;
    pdr->entity_instance = 1;
    pdr->container_id = 1;
    pdr->base_unit = PLDM_SENSOR_UNIT_WATTS;
    pdr->unit_modifier = 0;
    pdr->effecter_data_size = PLDM_EFFECTER_DATA_SIZE_UINT16;
    pdr->resolution = 1.0f;
    pdr->offset = 0.0f;
    pdr->range_field_format = PLDM_RANGE_FIELD_FORMAT_UINT16;
    pdr->range_field_support.byte = 0x1F;
    pdr->max_settable.value_u16 = 600;
    pdr->min_settable.value_u16 = 50;
    pdr->nominal_value.value_u16 = 500;
    pdr->normal_max.value_u16 = 600;
    pdr->normal_min.value_u16 = 50;
    pdr->rated_max.value_u16 = 600;
    pdr->rated_min.value_u16 = 50;
    return pdr;
}

std::vector<uint8_t> makeSetNumericEffecterValueResp(uint8_t completionCode)
{
    std::vector<uint8_t> response(
        sizeof(pldm_msg_hdr) + PLDM_SET_NUMERIC_EFFECTER_VALUE_RESP_BYTES, 0);
    auto* responseMsg = reinterpret_cast<pldm_msg*>(response.data());
    EXPECT_EQ(PLDM_SUCCESS, encode_set_numeric_effecter_value_resp(
                                0, completionCode, responseMsg,
                                PLDM_SET_NUMERIC_EFFECTER_VALUE_RESP_BYTES));
    return response;
}

std::vector<uint8_t> makeGetNumericEffecterValueResp()
{
    union_effecter_data_size pending{};
    union_effecter_data_size present{};
    pending.value_u16 = 550;
    present.value_u16 = 550;
    const size_t payloadLen =
        PLDM_GET_NUMERIC_EFFECTER_VALUE_MIN_RESP_BYTES + 2;
    std::vector<uint8_t> response(sizeof(pldm_msg_hdr) + payloadLen, 0);
    auto* responseMsg = reinterpret_cast<pldm_msg*>(response.data());
    EXPECT_EQ(PLDM_SUCCESS,
              encode_get_numeric_effecter_value_resp(
                  0, PLDM_SUCCESS, PLDM_EFFECTER_DATA_SIZE_UINT16,
                  EFFECTER_OPER_STATE_ENABLED_NOUPDATEPENDING,
                  reinterpret_cast<uint8_t*>(&pending),
                  reinterpret_cast<uint8_t*>(&present), responseMsg,
                  payloadLen));
    return response;
}

/** The knob bridge against the mock terminus manager: the effecter write
 *  completes inline, so Apply reports before returning. */
struct NstKnobBridgeTest : testing::Test
{
    NstKnobBridgeTest() :
        event(sdeventplus::Event::get_default()),
        reqHandler(nullptr, event, instanceIdDb, false, std::chrono::seconds(1),
                   2, std::chrono::milliseconds(100)),
        terminusManager(event, reqHandler, instanceIdDb, termini, 0x8, nullptr)
    {}

    void SetUp() override
    {
        const pldm::MctpInfo mctpInfo(
            12, kUuid, "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe", 1,
            std::nullopt, "xyz.openbmc_project.MCTP.Endpoint.BindingTypes.PCIe",
            std::nullopt);
        ASSERT_TRUE(terminusManager.mapTid(mctpInfo, kTid).has_value());
    }

    /** What Terminus::addNumericEffecter() creates for one watt effecter,
     *  with the PDR settable range as the CPU reports it. */
    std::shared_ptr<NumericEffecter> makeEffecter(const std::string& name)
    {
        auto pdr = makeWattEffecterPdr(nextId++);
        auto effecter = std::make_shared<NumericEffecter>(
            kTid, true, pdr, name, std::string{kInventoryPath},
            terminusManager);
        if (auto* watt = dynamic_cast<NumericEffecterWattInft*>(
                effecter->unitIntf.get()))
        {
            watt->pdrMinSettable(50);
            watt->pdrMaxSettable(600);
        }
        return effecter;
    }

    /** Run an Apply and return what it reported. */
    static std::optional<tal::nst::KnobStatus> run(
        const tal::nst::KnobApply& apply, double watts)
    {
        std::optional<tal::nst::KnobStatus> result;
        apply(watts, [&result](tal::nst::KnobStatus s) {
            EXPECT_FALSE(result.has_value()) << "done called twice";
            result = s;
        });
        return result;
    }

    void expectOkWrite()
    {
        auto response = makeSetNumericEffecterValueResp(PLDM_SUCCESS);
        ASSERT_EQ(PLDM_SUCCESS, terminusManager.enqueueResponse(response));
        response = makeGetNumericEffecterValueResp();
        ASSERT_EQ(PLDM_SUCCESS, terminusManager.enqueueResponse(response));
    }

    sdeventplus::Event event;
    TestInstanceIdDb instanceIdDb;
    pldm::requester::Handler<pldm::requester::Request> reqHandler;
    std::map<pldm::tid_t, std::shared_ptr<Terminus>> termini;
    MockTerminusManager terminusManager;
    uint16_t nextId = 0x100;
};

} // namespace

// ------------------------------------------------------------------ rules

TEST(NstRule, AuxNameIsTheTokenBeforeTheTrailingIndex)
{
    using nst::auxNameOf;
    EXPECT_EQ(auxNameOf("ProcessorModule_0_CPU_0_Power_0"), "Power");
    EXPECT_EQ(auxNameOf("ProcessorModule_0_CPU_0_CoreUtil_12"), "CoreUtil");
    EXPECT_EQ(auxNameOf("Power_0"), "Power");
    EXPECT_EQ(auxNameOf("ProcessorModule_0_CPU_0_Power"), "");
    EXPECT_EQ(auxNameOf("Power_0_"), "");
    EXPECT_EQ(auxNameOf("Power0"), "");
    EXPECT_EQ(auxNameOf("_0"), "");
    EXPECT_EQ(auxNameOf(""), "");
}

TEST(NstRule, DefinitionFromEntityTypeAndAuxName)
{
    using nst::definitionFor;
    const auto* cpuPower =
        definitionFor(PLDM_ENTITY_PROC, "ProcessorModule_0_CPU_0_Power_0");
    ASSERT_NE(cpuPower, nullptr);
    // The generated constant itself (one address per program): the module
    // keys its catalog lookup on it.
    EXPECT_EQ(cpuPower, &tal::nst::cpu::power);
    EXPECT_EQ(cpuPower->schemaId, tal::nst::cpu::schema_id);
    EXPECT_EQ(cpuPower->idOffset, tal::nst::cpu::power.idOffset);
    EXPECT_STREQ(cpuPower->revision, tal::nst::catalogue_revision);

    // The physical-entity bit does not change the rule.
    EXPECT_EQ(definitionFor(PLDM_ENTITY_PROC | 0x8000,
                            "ProcessorModule_1_CPU_0_TempAvg_0"),
              &tal::nst::cpu::die_temperature_avg);
    EXPECT_EQ(definitionFor(PLDM_ENTITY_PROC,
                            "ProcessorModule_0_CPU_0_TempAvg_0"),
              &tal::nst::cpu::die_temperature_avg);
    EXPECT_EQ(definitionFor(PLDM_ENTITY_PROC,
                            "ProcessorModule_0_CPU_0_TempLimit_0"),
              &tal::nst::cpu::thermal_limit);
    EXPECT_EQ(definitionFor(PLDM_ENTITY_PROC,
                            "ProcessorModule_0_CPU_0_Energy_0"),
              &tal::nst::cpu::energy);
    EXPECT_EQ(definitionFor(PLDM_ENTITY_PROC,
                            "ProcessorModule_0_CPU_0_EnforcedEDPc_0"),
              &tal::nst::cpu::edpc_enforced);

    EXPECT_EQ(definitionFor(PLDM_ENTITY_PROC,
                            "ProcessorModule_0_CPU_0_EnforcedEDPp_0"),
              &tal::nst::cpu::edpp_enforced);
    EXPECT_EQ(definitionFor(PLDM_ENTITY_PROC,
                            "ProcessorModule_1_CPU_0_ComputeOvertTemp_0"),
              &tal::nst::cpu::compute_overtemp);
    EXPECT_EQ(definitionFor(PLDM_ENTITY_PROC,
                            "ProcessorModule_1_CPU_0_SystemOvertTemp_0"),
              &tal::nst::cpu::system_overtemp);
    EXPECT_EQ(definitionFor(PLDM_ENTITY_PROC,
                            "ProcessorModule_0_CPU_0_CpuFreq_0"),
              &tal::nst::cpu::frequency);

    // Voltage regulator rails: the entity type tells them from the CPU's own
    // power; "Power" on a regulator is not a catalog row.
    EXPECT_EQ(definitionFor(PLDM_ENTITY_POWER_SUPPLY,
                            "ProcessorModule_0_Vreg_0_CpuPower_0"),
              &tal::nst::cpu::cpu_rail_power);
    EXPECT_EQ(definitionFor(PLDM_ENTITY_POWER_SUPPLY,
                            "ProcessorModule_0_Vreg_0_SocPower_0"),
              &tal::nst::cpu::soc_rail_power);
    EXPECT_EQ(definitionFor(PLDM_ENTITY_POWER_SUPPLY,
                            "ProcessorModule_0_Vreg_0_CpuVoltage_0"),
              &tal::nst::cpu::cpu_rail_voltage);
    EXPECT_EQ(definitionFor(PLDM_ENTITY_POWER_SUPPLY,
                            "ProcessorModule_0_Vreg_0_SocVoltage_0"),
              &tal::nst::cpu::soc_rail_voltage);
    EXPECT_EQ(definitionFor(PLDM_ENTITY_POWER_SUPPLY,
                            "ProcessorModule_0_Vreg_0_Power_0"),
              nullptr);
    // A rail quantity is a row only on the regulator, and a quantity of
    // the CPU only on the CPU: the same auxiliary name under the other
    // entity type is not streamed.
    EXPECT_EQ(definitionFor(PLDM_ENTITY_PROC,
                            "ProcessorModule_0_CPU_0_CpuVoltage_0"),
              nullptr);
    EXPECT_EQ(definitionFor(PLDM_ENTITY_PROC,
                            "ProcessorModule_0_CPU_0_SocVoltage_0"),
              nullptr);
    EXPECT_EQ(definitionFor(PLDM_ENTITY_POWER_SUPPLY,
                            "ProcessorModule_0_Vreg_0_CpuFreq_0"),
              nullptr);
    EXPECT_EQ(definitionFor(PLDM_ENTITY_POWER_SUPPLY,
                            "ProcessorModule_0_Vreg_0_EnforcedEDPp_0"),
              nullptr);
    // The catalog rows the six added names stand for: a receiver decodes
    // by the offset, so each is pinned.
    EXPECT_EQ(tal::nst::cpu::frequency.idOffset, 11u);
    EXPECT_EQ(tal::nst::cpu::cpu_rail_voltage.idOffset, 12u);
    EXPECT_EQ(tal::nst::cpu::soc_rail_voltage.idOffset, 13u);
    EXPECT_EQ(tal::nst::cpu::compute_overtemp.idOffset, 14u);
    EXPECT_EQ(tal::nst::cpu::system_overtemp.idOffset, 15u);
    EXPECT_EQ(tal::nst::cpu::edpp_enforced.idOffset, 16u);

    // Not streamed: the hot-swap controller's power (other entity), the
    // set-points and limits that are knobs or Redfish-only, core
    // utilisation, names without the trailing index, aux-name-only names of
    // another quantity.
    EXPECT_EQ(definitionFor(PLDM_ENTITY_SYS_BOARD,
                            "ProcessorModule_0_HSC_0_Power_0"),
              nullptr);
    EXPECT_EQ(definitionFor(PLDM_ENTITY_PROC,
                            "ProcessorModule_0_CPU_0_TDPPowerVolatile_0"),
              nullptr);
    EXPECT_EQ(definitionFor(PLDM_ENTITY_PROC,
                            "ProcessorModule_0_CPU_0_CoreUtil_12"),
              nullptr);
    EXPECT_EQ(definitionFor(PLDM_ENTITY_PROC, "ProcessorModule_0_CPU_0_Power"),
              nullptr);
    EXPECT_EQ(definitionFor(PLDM_ENTITY_PROC, "Power_0_"), nullptr);
    EXPECT_EQ(definitionFor(PLDM_ENTITY_PROC, ""), nullptr);
    // Plain aux names (firmware without the entity tag) still match.
    EXPECT_EQ(definitionFor(PLDM_ENTITY_PROC, "Power_0"),
              &tal::nst::cpu::power);
}

TEST(NstRule, CpuPowerKnobIsTheVolatileTdpCap)
{
    EXPECT_TRUE(
        nst::isCpuPowerKnob("ProcessorModule_0_CPU_0_TDPPowerVolatile_0"));
    EXPECT_TRUE(nst::isCpuPowerKnob("CPU_1_TDPPowerVolatile_0"));
    EXPECT_FALSE(
        nst::isCpuPowerKnob("ProcessorModule_0_CPU_0_TDPPowerNonvolatile_0"));
    EXPECT_FALSE(
        nst::isCpuPowerKnob("ProcessorModule_0_CPU_0_EDPpPowerVolatile_0"));
    EXPECT_FALSE(nst::isCpuPowerKnob("TDPPowerVolatile"));
    // The knob the terminus declares is the catalog's one-shot TDP limit.
    EXPECT_EQ(tal::nst::cpu::knobs::tdp_limit_oneshot.schemaId,
              tal::nst::cpu::schema_id);
    EXPECT_EQ(tal::nst::cpu::knobs::tdp_limit_oneshot.type,
              tal::nst::KnobType::CPUPower);
    EXPECT_TRUE(tal::nst::cpu::knobs::tdp_limit_oneshot.announce);
}

TEST(NstCpuDetail, SerialIsWrittenAsRedfishShowsIt)
{
    // The pair observed on the VR bench, 15 Nov 2026: the value inside the
    // inventory event JSON (persisted by nvidiainfo) and the SerialNumber
    // Redfish serves for Processors/CPU_0.
    EXPECT_EQ(nst::redfishCpuSerial("080581c0-14000000-7818c181-00000001"),
              "0100000081C1187800000014C0810508");
    EXPECT_EQ(nst::redfishCpuSerial("080581c0-14000000-7818c181-00000001"),
              nst::redfishCpuSerial("080581C0-14000000-7818C181-00000001"));
    // Anything that is not four hyphenated 8-digit hex words passes through.
    EXPECT_EQ(nst::redfishCpuSerial("0100000081C1187800000014C0810508"),
              "0100000081C1187800000014C0810508");
    EXPECT_EQ(nst::redfishCpuSerial("080581c0_14000000_7818c181_00000001"),
              "080581c0_14000000_7818c181_00000001");
    EXPECT_EQ(nst::redfishCpuSerial("080581cg-14000000-7818c181-00000001"),
              "080581cg-14000000-7818c181-00000001");
    EXPECT_EQ(nst::redfishCpuSerial(""), "");
}

TEST(NstCpuDetail, DetailFromTheInventoryEventJson)
{
    constexpr std::string_view json = R"({"Processor":[{"Socket":0,
        "Manufacturer":"NVIDIA","Model":"Vera",
        "SerialNumber":"080581c0-14000000-7818c181-00000001"}],
        "Memory":[],"PCIeSlots":[]})";
    const auto detail = nst::cpuDetailFromInventoryJson(json);
    ASSERT_TRUE(detail.has_value());
    EXPECT_EQ(detail->model, "Vera");
    EXPECT_EQ(detail->serial, "0100000081C1187800000014C0810508");

    // A processor entry without the fields: detail with empty fields (the
    // module keeps its current values for empty fields).
    const auto bare =
        nst::cpuDetailFromInventoryJson(R"({"Processor":[{"Socket":0}]})");
    ASSERT_TRUE(bare.has_value());
    EXPECT_TRUE(bare->model.empty());
    EXPECT_TRUE(bare->serial.empty());

    // Not JSON, no processor array, empty array: nothing to describe.
    EXPECT_FALSE(nst::cpuDetailFromInventoryJson("not json").has_value());
    EXPECT_FALSE(
        nst::cpuDetailFromInventoryJson(R"({"Memory":[]})").has_value());
    EXPECT_FALSE(
        nst::cpuDetailFromInventoryJson(R"({"Processor":[]})").has_value());
}

TEST(NstCpuDetail, DescribeWithoutIdentityOrDetailIsANoOp)
{
    // No module is initialized in this test: describeDevice is a no-op in
    // the aggregator, so these only prove the guards do not throw.
    EXPECT_NO_THROW(
        nst::describeCpu("", R"({"Processor":[{"Model":"Vera"}]})"));
    EXPECT_NO_THROW(nst::describeCpu(kIdentity, "not json"));
    EXPECT_NO_THROW(
        nst::describeCpu(kIdentity, R"({"Processor":[{"Socket":0}]})"));
    EXPECT_NO_THROW(
        nst::describeCpu(kIdentity, R"({"Processor":[{"Model":"Vera",
        "SerialNumber":"080581c0-14000000-7818c181-00000001"}]})"));
}

TEST(NstCpuDetail, MalformedInventoryJsonYieldsNoDetailOrPartialDetail)
{
    // Valid JSON that is not an object, a processor list that is not a
    // list, and a first entry that is not an object: nothing to describe.
    EXPECT_FALSE(nst::cpuDetailFromInventoryJson("[]").has_value());
    EXPECT_FALSE(nst::cpuDetailFromInventoryJson("42").has_value());
    EXPECT_FALSE(
        nst::cpuDetailFromInventoryJson(R"({"Processor":1})").has_value());
    EXPECT_FALSE(
        nst::cpuDetailFromInventoryJson(R"({"Processor":[1]})").has_value());

    // Fields of the wrong type are ignored; the entry still parses.
    const auto wrongTypes = nst::cpuDetailFromInventoryJson(
        R"({"Processor":[{"Model":5,"SerialNumber":7}]})");
    ASSERT_TRUE(wrongTypes.has_value());
    EXPECT_TRUE(wrongTypes->model.empty());
    EXPECT_TRUE(wrongTypes->serial.empty());

    // Only one of the two present.
    const auto modelOnly =
        nst::cpuDetailFromInventoryJson(R"({"Processor":[{"Model":"Vera"}]})");
    ASSERT_TRUE(modelOnly.has_value());
    EXPECT_EQ(modelOnly->model, "Vera");
    EXPECT_TRUE(modelOnly->serial.empty());
    const auto serialOnly = nst::cpuDetailFromInventoryJson(
        R"({"Processor":[{"SerialNumber":"abc"}]})");
    ASSERT_TRUE(serialOnly.has_value());
    EXPECT_TRUE(serialOnly->model.empty());
    EXPECT_EQ(serialOnly->serial, "abc");

    // A serial with no hex digit in a word is passed through as it is.
    EXPECT_EQ(nst::redfishCpuSerial("gggggggg-14000000-7818c181-00000001"),
              "gggggggg-14000000-7818c181-00000001");

    // With one field present the device is still described; the module
    // keeps its current value for the empty one. No module here, so this
    // only proves the paths do not throw.
    EXPECT_NO_THROW(
        nst::describeCpu(kIdentity, R"({"Processor":[{"Model":"Vera"}]})"));
    EXPECT_NO_THROW(nst::describeCpu(
        kIdentity, R"({"Processor":[{"SerialNumber":"abc"}]})"));
}

TEST(NstRule, KnobStatusFromRc)
{
    EXPECT_EQ(nst::knobStatusFromRc(PLDM_SUCCESS), tal::nst::KnobStatus::Ok);
    EXPECT_EQ(nst::knobStatusFromRc(PLDM_ERROR_INVALID_DATA),
              tal::nst::KnobStatus::InvalidValue);
    EXPECT_EQ(nst::knobStatusFromRc(PLDM_ERROR_NOT_READY),
              tal::nst::KnobStatus::Timeout);
    EXPECT_EQ(nst::knobStatusFromRc(PLDM_ERROR_UNSUPPORTED_PLDM_CMD),
              tal::nst::KnobStatus::Unsupported);
    EXPECT_EQ(nst::knobStatusFromRc(PLDM_ERROR), tal::nst::KnobStatus::Failed);
    EXPECT_EQ(nst::knobStatusFromRc(PLDM_ERROR_INVALID_LENGTH),
              tal::nst::KnobStatus::Failed);
    EXPECT_EQ(nst::knobStatusFromRc(-1), tal::nst::KnobStatus::Failed);
}

// ------------------------------------------------------------ feed record

TEST_F(NstKnobBridgeTest, IdentityIsTheCpuPositionFromTheConfiguration)
{
    // The identity the records, the knob and the detail carry is the CPU
    // position "CPU_<instance>" the terminus configuration assigns, the
    // entity-manager Instance of the CPU device (the Redfish CPU_<n>): a
    // terminus without a position has none (the module drops its records
    // before any lookup), two positions are two devices, the terminus name,
    // the CPU index of the sensor names and the UUIDs play no part, and a
    // second terminus at the same position on another tray forms the same
    // text.
    std::string uuidD1 = "00000000-0000-0000-0000-0000000000d1";
    Terminus bare(0xD1, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuidD1,
                  terminusManager);
    EXPECT_TRUE(bare.nstIdentity().empty());
    bare.setTerminusName("ProcessorModule_0");
    EXPECT_TRUE(bare.nstIdentity().empty()) << "a name is not a position";
    bare.setCpuIndex(0);
    EXPECT_TRUE(bare.nstIdentity().empty())
        << "the CPU index of the sensor names is not a position";

    std::string uuidD2 = "00000000-0000-0000-0000-0000000000d2";
    Terminus cpu0(0xD2, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuidD2,
                  terminusManager);
    cpu0.setTerminusName("ProcessorModule_0");
    cpu0.setCpuIndex(0);
    cpu0.setCpuPosition(0);
    EXPECT_EQ(cpu0.nstIdentity(), "CPU_0");
    EXPECT_EQ(cpu0.sensorNameFor(PLDM_ENTITY_PROC, "Power_0"),
              "ProcessorModule_0_CPU_0_Power_0");

    // One CPU per module (the HMC): the second CPU is CPU index 0 of its
    // module too, but it sits at position 1 of the tray.
    std::string uuidD3 = "00000000-0000-0000-0000-0000000000d3";
    Terminus cpu1(0xD3, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuidD3,
                  terminusManager);
    cpu1.setTerminusName("ProcessorModule_1");
    cpu1.setCpuIndex(0);
    cpu1.setCpuPosition(1);
    EXPECT_EQ(cpu1.nstIdentity(), "CPU_1");
    EXPECT_NE(cpu0.nstIdentity(), cpu1.nstIdentity());
    EXPECT_EQ(cpu1.sensorNameFor(PLDM_ENTITY_PROC, "Power_0"),
              "ProcessorModule_1_CPU_0_Power_0")
        << "the sensor names keep the per-module index";

    // Two CPUs on one module (a BMC): positions 0 and 1 again, whatever
    // the module.
    std::string uuidD5 = "00000000-0000-0000-0000-0000000000d5";
    Terminus secondOnModule(0xD5, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuidD5,
                            terminusManager);
    secondOnModule.setTerminusName("ProcessorModule_0");
    secondOnModule.setCpuIndex(1);
    secondOnModule.setCpuPosition(1);
    EXPECT_EQ(secondOnModule.nstIdentity(), cpu1.nstIdentity());

    // Another tray: a different MCTP UUID behind the same position gives
    // the same identity (CPU URNs no longer depend on the UUID).
    std::string uuidD4 = "a4b00c3b-427f-4da3-b4b6-7a967d171955";
    Terminus otherTray(0xD4, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuidD4,
                       terminusManager);
    otherTray.setCpuPosition(0);
    EXPECT_EQ(otherTray.nstIdentity(), cpu0.nstIdentity());

    // The sensor copies the text into its own buffer (unchanged).
    std::string inventoryPath = kInventoryPath;
    std::string name = "ProcessorModule_0_CPU_0_Power_0";
    auto sensor = std::make_shared<NumericSensor>(
        kTid, true,
        makeNumericSensorPdr(0x203, PLDM_ENTITY_PROC, PLDM_SENSOR_UNIT_WATTS),
        name, inventoryPath, nullptr);
    sensor->setNstFacts(
        nst::definitionFor(std::get<1>(sensor->getEntityInfo()), name),
        cpu0.nstIdentity());
    EXPECT_EQ(sensor->nstIdentity, "CPU_0");
    EXPECT_NE(sensor->nstIdentity.data(), cpu0.nstIdentity().data());
}

TEST(NstPeriod, IsThePeriodOfThePollingLoopOfTheSensor)
{
    constexpr uint32_t fastMs = SENSOR_POLLING_TIME;
    constexpr uint32_t slowMs = DEFAULT_RR_REFRESH_LIMIT_IN_MS;
    constexpr uint64_t fastUsec = uint64_t{fastMs} * 1000;
    constexpr uint64_t slowUsec = uint64_t{slowMs} * 1000;
    constexpr uint64_t notPolled = std::numeric_limits<uint64_t>::max();
    // priority: the polling cycle, whatever interval the PDR states
    EXPECT_EQ(nst::periodMs(true, 0), fastMs);
    EXPECT_EQ(nst::periodMs(true, fastUsec), fastMs);
    EXPECT_EQ(nst::periodMs(true, fastUsec + 1), fastMs);
    EXPECT_EQ(nst::periodMs(true, 1000000), fastMs);
    EXPECT_EQ(nst::periodMs(true, 5 * fastUsec), fastMs);
    EXPECT_EQ(nst::periodMs(true, notPolled - 1), fastMs);
    // round-robin: the refresh limit, whatever interval the PDR states
    EXPECT_EQ(nst::periodMs(false, 0), slowMs);
    EXPECT_EQ(nst::periodMs(false, slowUsec + 5000), slowMs);
    EXPECT_EQ(nst::periodMs(false, notPolled - 1), slowMs);
    // no PDR interval: the sensor is not polled, nothing is stated
    EXPECT_EQ(nst::periodMs(true, notPolled), 0u);
    EXPECT_EQ(nst::periodMs(false, notPolled), 0u);
    static_assert(nst::periodMs(true, 0) == fastMs);
    static_assert(nst::periodMs(false, 0) == slowMs);
}

// The stated period is a lower bound: the read rule of a sensor
// (NumericSensor::needsUpdate) never accepts a reading sooner than the
// period after the last one, at the times the polling loop asks. Fixed
// timestamps, no clock.
TEST(NstPeriod, ReadRuleNeverAcceptsAGapShorterThanTheStatedPeriod)
{
    constexpr uint64_t cycleUsec = uint64_t{SENSOR_POLLING_TIME} * 1000;
    constexpr uint64_t limitUsec =
        uint64_t{DEFAULT_RR_REFRESH_LIMIT_IN_MS} * 1000;
    std::string inventoryPath = kInventoryPath;
    std::string name = "ProcessorModule_0_CPU_0_Power_0";
    auto sensor = std::make_shared<NumericSensor>(
        kTid, true,
        makeNumericSensorPdr(0x203, PLDM_ENTITY_PROC, PLDM_SENSOR_UNIT_WATTS),
        name, inventoryPath, nullptr);
    constexpr uint64_t t0 = 1000000000;
    // PDR intervals shorter than, equal to, just over and well over a cycle
    for (uint64_t interval :
         {uint64_t{0}, cycleUsec / 2, cycleUsec, cycleUsec + 1000,
          uint64_t{1000000}, 5 * cycleUsec + 1})
    {
        sensor->updateTime = interval;
        // Priority: the loop asks once per cycle, and a cycle can run
        // late (here by 2 ms). The first tick that is accepted is the gap.
        sensor->isPriority = true;
        sensor->setLastUpdatedTimeStamp(t0);
        uint64_t gapUsec = 0;
        for (uint64_t tick = 1; tick <= 8 && gapUsec == 0; ++tick)
        {
            const uint64_t t = t0 + tick * (cycleUsec + 2000);
            if (sensor->needsUpdate(t))
            {
                gapUsec = t - t0;
            }
        }
        ASSERT_NE(gapUsec, 0u) << interval;
        EXPECT_GE(gapUsec, uint64_t{nst::periodMs(true, interval)} * 1000)
            << interval;
        // Round-robin: nothing is accepted at the refresh limit or before
        // it; the period states that limit.
        sensor->isPriority = false;
        sensor->setLastUpdatedTimeStamp(t0);
        EXPECT_FALSE(sensor->needsUpdate(t0 + limitUsec)) << interval;
        EXPECT_FALSE(sensor->needsUpdate(
            t0 + uint64_t{nst::periodMs(false, interval)} * 1000 - 1))
            << interval;
    }
}

TEST(NstFeedRecord, SensorFactsRideOnEveryRecord)
{
    using pldm::shmem_utils::SharedMemoryManager;
    // Drop whatever an earlier test left in the process-wide batch.
    SharedMemoryManager::updateAggregateTelemetryOnTAL();
    ASSERT_EQ(SharedMemoryManager::pendingCount(), 0u);

    // A sensor the rule streams, with its facts set the way the Terminus
    // does at creation, and a sensor outside the set, left as it is.
    std::string inventoryPath = kInventoryPath;
    std::string streamedName = "ProcessorModule_0_CPU_0_Power_0";
    auto streamed = std::make_shared<NumericSensor>(
        kTid, true,
        makeNumericSensorPdr(0x201, PLDM_ENTITY_PROC, PLDM_SENSOR_UNIT_WATTS),
        streamedName, inventoryPath, nullptr);
    streamed->setNstFacts(
        nst::definitionFor(std::get<1>(streamed->getEntityInfo()),
                           streamedName),
        kIdentity);
    std::string plainName = "ProcessorModule_0_HSC_0_Power_0";
    auto plain = std::make_shared<NumericSensor>(
        kTid, true,
        makeNumericSensorPdr(0x202, PLDM_ENTITY_SYS_BOARD,
                             PLDM_SENSOR_UNIT_WATTS),
        plainName, inventoryPath, nullptr);
    plain->setNstFacts(
        nst::definitionFor(std::get<1>(plain->getEntityInfo()), plainName),
        kIdentity);
    EXPECT_EQ(streamed->nstDefinition, &tal::nst::cpu::power);
    EXPECT_EQ(streamed->nstIdentity, kIdentity);
    EXPECT_EQ(plain->nstDefinition, nullptr);

    // The entity inventory resolved (the shmem gate): readings are fed.
    const std::vector<std::string> inventory{kInventoryPath};
    streamed->setInventoryPaths(inventory, false);
    plain->setInventoryPaths(inventory, false);
    streamed->updateReading(true, true, 123.0);
    plain->updateReading(true, true, 45.0);
    ASSERT_EQ(SharedMemoryManager::pendingCount(), 2u);
    const auto& batch = SharedMemoryManager::pending();
    EXPECT_EQ(batch[0].devicePath, streamed->path);
    EXPECT_EQ(batch[0].propName, "Value");
    EXPECT_EQ(batch[0].definition, &tal::nst::cpu::power);
    EXPECT_EQ(batch[0].identity, kIdentity);
    // The view points into the sensor's own copy, not into a caller buffer.
    EXPECT_EQ(batch[0].identity.data(), streamed->nstIdentity.data());
    EXPECT_EQ(batch[1].devicePath, plain->path);
    EXPECT_EQ(batch[1].definition, nullptr);
    EXPECT_TRUE(batch[1].identity.empty());
    // The third fact: the period of the loop the sensor is polled in, as
    // the sensor stands when the record is made. A sensor outside the
    // streamed set states none.
    EXPECT_EQ(batch[0].periodMs,
              nst::periodMs(streamed->isPriority, streamed->updateTime));
    EXPECT_EQ(batch[1].periodMs, 0u);
    streamed->updateTime = 0; // the PDR asks for no slower rate
    streamed->isPriority = true;
    streamed->updateReading(true, true, 124.0);
    streamed->isPriority = false; // the polling lists were rebuilt
    streamed->updateReading(true, true, 125.0);
    ASSERT_EQ(SharedMemoryManager::pendingCount(), 4u);
    EXPECT_EQ(SharedMemoryManager::pending()[2].periodMs,
              static_cast<uint32_t>(SENSOR_POLLING_TIME));
    EXPECT_EQ(SharedMemoryManager::pending()[3].periodMs,
              static_cast<uint32_t>(DEFAULT_RR_REFRESH_LIMIT_IN_MS));

    // Destroying a sensor flushes the batch first: no record is left
    // viewing a buffer that is gone.
    streamed.reset();
    EXPECT_EQ(SharedMemoryManager::pendingCount(), 0u);
}

TEST(NstFeedRecord, NothingIsQueuedWhileTheInventoryIsTheDefaultOne)
{
    using pldm::shmem_utils::SharedMemoryManager;
    SharedMemoryManager::updateAggregateTelemetryOnTAL();
    ASSERT_EQ(SharedMemoryManager::pendingCount(), 0u);

    // A streamed sensor whose entity inventory is not resolved yet (still
    // on the system-chassis fallback) is not handed to nvidia-tal.
    std::string inventoryPath = kInventoryPath;
    std::string name = "ProcessorModule_0_CPU_0_Power_0";
    auto sensor = std::make_shared<NumericSensor>(
        kTid, true,
        makeNumericSensorPdr(0x2F0, PLDM_ENTITY_PROC, PLDM_SENSOR_UNIT_WATTS),
        name, inventoryPath, nullptr);
    sensor->setNstFacts(&tal::nst::cpu::power, kIdentity);
    sensor->updateReading(true, true, 10.0);
    EXPECT_EQ(SharedMemoryManager::pendingCount(), 0u);

    // The unavailable reading of a resolved sensor is queued, flagged.
    sensor->setInventoryPaths({kInventoryPath}, false);
    sensor->updateReading(false, false,
                          std::numeric_limits<double>::quiet_NaN());
    EXPECT_EQ(SharedMemoryManager::pendingCount(), 1u);
    SharedMemoryManager::updateAggregateTelemetryOnTAL();
}

TEST(NstFeedRecord, RemovingTheValueInterfaceFlushesTheQueuedBatchFirst)
{
    using pldm::shmem_utils::SharedMemoryManager;
    SharedMemoryManager::updateAggregateTelemetryOnTAL();
    ASSERT_EQ(SharedMemoryManager::pendingCount(), 0u);

    // A streamed sensor on the Sensor.Value interface and one on the
    // Metric.Value interface (counts): removing the interface hands the
    // queued record to nvidia-tal while the sensor's identity buffer and
    // interface name are still there, then withdraws the registration.
    const std::vector<std::string> inventory{kInventoryPath};
    std::string inventoryPath = kInventoryPath;
    struct Case
    {
        uint8_t unit;
        std::string name;
    };
    const std::vector<Case> cases{
        {PLDM_SENSOR_UNIT_WATTS, "ProcessorModule_0_CPU_0_Power_0"},
        {PLDM_SENSOR_UNIT_COUNTS, "ProcessorModule_0_CPU_0_Count_0"}};
    uint16_t id = 0x300;
    for (const auto& c : cases)
    {
        std::string name = c.name;
        auto sensor = std::make_shared<NumericSensor>(
            kTid, true, makeNumericSensorPdr(id++, PLDM_ENTITY_PROC, c.unit),
            name, inventoryPath, nullptr);
        sensor->setNstFacts(&tal::nst::cpu::power, kIdentity);
        sensor->setInventoryPaths(inventory, false);
        sensor->updateReading(true, true, 10.0);
        ASSERT_EQ(SharedMemoryManager::pendingCount(), 1u) << c.name;

        sensor->removeValueIntf();
        EXPECT_EQ(SharedMemoryManager::pendingCount(), 0u) << c.name;

        // Nothing left to withdraw: a second removal and the destructor
        // do not touch the gone interface again.
        sensor->removeValueIntf();
        sensor.reset();
        EXPECT_EQ(SharedMemoryManager::pendingCount(), 0u) << c.name;
    }

    // A sensor that is not streamed queued no identity view: removing its
    // interface leaves the batch alone.
    std::string plainName = "ProcessorModule_0_HSC_0_Power_0";
    auto plain = std::make_shared<NumericSensor>(
        kTid, true,
        makeNumericSensorPdr(id++, PLDM_ENTITY_SYS_BOARD,
                             PLDM_SENSOR_UNIT_WATTS),
        plainName, inventoryPath, nullptr);
    plain->setInventoryPaths(inventory, false);
    plain->updateReading(true, true, 10.0);
    ASSERT_EQ(SharedMemoryManager::pendingCount(), 1u);
    plain->removeValueIntf();
    EXPECT_EQ(SharedMemoryManager::pendingCount(), 1u);
    SharedMemoryManager::updateAggregateTelemetryOnTAL();
}

// ------------------------------------------------------------ knob bridge

TEST_F(NstKnobBridgeTest, ApplyWritesTheEffecterAndReportsOk)
{
    auto effecter = makeEffecter("ProcessorModule_0_CPU_0_TDPPowerVolatile_0");
    auto apply = nst::makeCpuPowerApply(effecter);
    ASSERT_TRUE(apply);
    expectOkWrite();

    EXPECT_EQ(run(apply, 550.0), tal::nst::KnobStatus::Ok);
    // One SetNumericEffecterValue (then the read-back) went to the terminus.
    ASSERT_GE(terminusManager.requests.size(), 1u);
    const auto* req =
        reinterpret_cast<const pldm_msg*>(terminusManager.requests[0].data());
    EXPECT_EQ(req->hdr.command, PLDM_SET_NUMERIC_EFFECTER_VALUE);
}

TEST_F(NstKnobBridgeTest, ApplyReportsTheTerminusCompletionCode)
{
    auto effecter = makeEffecter("ProcessorModule_0_CPU_0_TDPPowerVolatile_0");
    auto apply = nst::makeCpuPowerApply(effecter);

    auto response = makeSetNumericEffecterValueResp(PLDM_ERROR_INVALID_DATA);
    ASSERT_EQ(PLDM_SUCCESS, terminusManager.enqueueResponse(response));
    response = makeGetNumericEffecterValueResp();
    ASSERT_EQ(PLDM_SUCCESS, terminusManager.enqueueResponse(response));
    EXPECT_EQ(run(apply, 550.0), tal::nst::KnobStatus::InvalidValue);

    response = makeSetNumericEffecterValueResp(PLDM_ERROR_UNSUPPORTED_PLDM_CMD);
    ASSERT_EQ(PLDM_SUCCESS, terminusManager.enqueueResponse(response));
    response = makeGetNumericEffecterValueResp();
    ASSERT_EQ(PLDM_SUCCESS, terminusManager.enqueueResponse(response));
    EXPECT_EQ(run(apply, 550.0), tal::nst::KnobStatus::Unsupported);
}

TEST_F(NstKnobBridgeTest, ApplyRejectsOutOfRangeWithoutAWrite)
{
    auto effecter = makeEffecter("ProcessorModule_0_CPU_0_TDPPowerVolatile_0");
    auto apply = nst::makeCpuPowerApply(effecter);

    EXPECT_EQ(run(apply, 1000.0),
              tal::nst::KnobStatus::InvalidValue); // above the PDR max
    EXPECT_EQ(run(apply, 10.0),
              tal::nst::KnobStatus::InvalidValue); // below the PDR min
    EXPECT_EQ(run(apply, -5.0), tal::nst::KnobStatus::InvalidValue);
    EXPECT_EQ(run(apply, std::numeric_limits<double>::quiet_NaN()),
              tal::nst::KnobStatus::InvalidValue);
    EXPECT_EQ(run(apply, 5e9), tal::nst::KnobStatus::InvalidValue);
    EXPECT_TRUE(terminusManager.requests.empty());
}

TEST_F(NstKnobBridgeTest, ApplyFailsWhenTheWriteFails)
{
    auto effecter = makeEffecter("ProcessorModule_0_CPU_0_TDPPowerVolatile_0");
    auto apply = nst::makeCpuPowerApply(effecter);
    // No response queued: the mock manager fails the exchange.
    EXPECT_EQ(run(apply, 550.0), tal::nst::KnobStatus::Failed);
    EXPECT_EQ(terminusManager.requests.size(), 1u);
}

TEST_F(NstKnobBridgeTest, ApplyAfterTheEffecterIsGoneFails)
{
    auto effecter = makeEffecter("ProcessorModule_0_CPU_0_TDPPowerVolatile_0");
    auto apply = nst::makeCpuPowerApply(effecter); // the module's copy

    // The terminus drops the object while a request is on its way.
    effecter.reset();

    EXPECT_EQ(run(apply, 550.0), tal::nst::KnobStatus::Failed);
    EXPECT_TRUE(terminusManager.requests.empty());
}

TEST_F(NstKnobBridgeTest, ApplyKeepsTheEffecterAliveUntilDone)
{
    // The only strong reference is the one pldmd's terminus holds.
    auto owner = makeEffecter("ProcessorModule_0_CPU_0_TDPPowerVolatile_0");
    std::weak_ptr<NumericEffecter> weak = owner;
    auto apply = nst::makeCpuPowerApply(owner);
    ASSERT_EQ(weak.use_count(), 1);
    expectOkWrite();

    int calls = 0;
    std::optional<tal::nst::KnobStatus> status;
    apply(550.0, [&](tal::nst::KnobStatus s) {
        ++calls;
        status = s;
        // A PDR-repository-changed event lands while the write is still
        // being completed: the terminus drops its only reference ...
        owner.reset();
        // ... and the effecter outlives it, held by the write's completion,
        // so the coroutine that refers to it finishes on a live object.
        EXPECT_FALSE(weak.expired());
        EXPECT_GE(weak.use_count(), 1);
    });
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(status, tal::nst::KnobStatus::Ok);
    ASSERT_GE(terminusManager.requests.size(), 1u);
    const auto* req =
        reinterpret_cast<const pldm_msg*>(terminusManager.requests[0].data());
    EXPECT_EQ(req->hdr.command, PLDM_SET_NUMERIC_EFFECTER_VALUE);
    // Released once the write has finished; the Apply holds it weakly only.
    EXPECT_TRUE(weak.expired());
}

TEST_F(NstKnobBridgeTest, ACompletionThatThrowsIsSwallowedAndCalledOnce)
{
    auto effecter = makeEffecter("ProcessorModule_0_CPU_0_TDPPowerVolatile_0");
    auto* watt =
        dynamic_cast<NumericEffecterWattInft*>(effecter->unitIntf.get());
    ASSERT_NE(watt, nullptr);
    expectOkWrite();

    int calls = 0;
    int rc = -1;
    EXPECT_NO_THROW(watt->setPowerCapAsync(550, [&](int r) {
        ++calls;
        rc = r;
        throw std::runtime_error("completion failed");
    }));
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(rc, PLDM_SUCCESS);

    // Out of the PDR range: thrown to the caller, done never called.
    calls = 0;
    EXPECT_THROW(watt->setPowerCapAsync(1000, [&](int) { ++calls; }),
                 errors::InvalidArgument);
    EXPECT_EQ(calls, 0);
}

TEST_F(NstKnobBridgeTest, ApplyOnAnEffecterWithoutAWattInterfaceIsUnsupported)
{
    // An effecter whose PDR unit is not watts has no PowerCap interface to
    // write through.
    auto pdr = makeWattEffecterPdr(nextId++);
    pdr->base_unit = PLDM_SENSOR_UNIT_NONE;
    auto effecter = std::make_shared<NumericEffecter>(
        kTid, true, pdr, "ProcessorModule_0_CPU_0_TDPPowerVolatile_0",
        std::string{kInventoryPath}, terminusManager);
    ASSERT_EQ(dynamic_cast<NumericEffecterWattInft*>(effecter->unitIntf.get()),
              nullptr);
    auto apply = nst::makeCpuPowerApply(effecter);

    EXPECT_EQ(run(apply, 550.0), tal::nst::KnobStatus::Unsupported);
    EXPECT_TRUE(terminusManager.requests.empty());
}

TEST_F(NstKnobBridgeTest, PostRunsTheJobOnTheEventLoop)
{
    const auto post = nst::loopPost();
    ASSERT_TRUE(post);

    bool ran = false;
    post([&ran] { ran = true; });
    EXPECT_FALSE(ran); // queued, not run on the caller

    for (int i = 0; i < 10 && !ran; ++i)
    {
        event.run(sdeventplus::SdEventDuration{100000});
    }
    EXPECT_TRUE(ran);
}
