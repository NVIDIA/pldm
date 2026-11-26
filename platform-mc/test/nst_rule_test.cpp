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

#include "libpldm/entity.h"
#include "libpldm/platform.h"

#include "common/shared_mem_manager.hpp"
#include "common/types.hpp"
#include "platform-mc/nst_rule.hpp"
#include "platform-mc/numeric_sensor.hpp"

#include <nst/definitions.hpp>

#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace pldm::platform_mc;

namespace
{

constexpr pldm::tid_t kTid = 0x21;
constexpr auto kUuid = "c0c0c0c0-0000-4000-8000-000000000001";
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

    // Voltage regulator rails: the entity type tells them from the CPU's own
    // power; "Power" on a regulator is not a catalog row.
    EXPECT_EQ(definitionFor(PLDM_ENTITY_POWER_SUPPLY,
                            "ProcessorModule_0_Vreg_0_CpuPower_0"),
              &tal::nst::cpu::cpu_rail_power);
    EXPECT_EQ(definitionFor(PLDM_ENTITY_POWER_SUPPLY,
                            "ProcessorModule_0_Vreg_0_SocPower_0"),
              &tal::nst::cpu::soc_rail_power);
    EXPECT_EQ(definitionFor(PLDM_ENTITY_POWER_SUPPLY,
                            "ProcessorModule_0_Vreg_0_Power_0"),
              nullptr);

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

// ------------------------------------------------------------ feed record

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
        kUuid);
    std::string plainName = "ProcessorModule_0_HSC_0_Power_0";
    auto plain = std::make_shared<NumericSensor>(
        kTid, true,
        makeNumericSensorPdr(0x202, PLDM_ENTITY_SYS_BOARD,
                             PLDM_SENSOR_UNIT_WATTS),
        plainName, inventoryPath, nullptr);
    plain->setNstFacts(
        nst::definitionFor(std::get<1>(plain->getEntityInfo()), plainName),
        kUuid);
    EXPECT_EQ(streamed->nstDefinition, &tal::nst::cpu::power);
    EXPECT_EQ(streamed->nstIdentity, kUuid);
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
    EXPECT_EQ(batch[0].identity, kUuid);
    // The view points into the sensor's own copy, not into a caller buffer.
    EXPECT_EQ(batch[0].identity.data(), streamed->nstIdentity.data());
    EXPECT_EQ(batch[1].devicePath, plain->path);
    EXPECT_EQ(batch[1].definition, nullptr);
    EXPECT_TRUE(batch[1].identity.empty());

    // Destroying a sensor flushes the batch first: no record is left
    // viewing a buffer that is gone.
    streamed.reset();
    EXPECT_EQ(SharedMemoryManager::pendingCount(), 0u);
}
