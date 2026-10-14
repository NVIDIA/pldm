/*
 * SPDX-FileCopyrightText: Copyright (c) 2021-2024 NVIDIA CORPORATION &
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
#include "libpldm/entity.h"

#include "common/dBusAsyncUtils.hpp"
#include "common/instance_id.hpp"
#include "oem/nvidia/platform-mc/mirrorEffecter.hpp"
#include "oem/nvidia/platform-mc/oem_nvidia.hpp"
#include "oem/nvidia/platform-mc/remoteDebug.hpp"
#include "oem/nvidia/platform-mc/state_set/memoryPerformance.hpp"
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wkeyword-macro"
#endif
#define private public
#include "oem/nvidia/platform-mc/staticPowerHint.hpp"
#undef private
#ifdef __clang__
#pragma clang diagnostic pop
#endif
#include "platform-mc/errors.hpp"
#include "platform-mc/state_set/ethIBPortLinkState.hpp"
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wkeyword-macro"
#endif
#define private public
#define protected public
#include "platform-mc/terminus.hpp"
#undef protected
#undef private
#ifdef __clang__
#pragma clang diagnostic pop
#endif
#include "mock_terminus_manager.hpp"
#ifdef ENABLE_NST
#include "platform-mc/nst_rule.hpp"
#include "platform-mc/numeric_effecter_power_cap.hpp"
#endif
#include "platform-mc/platform_manager.hpp"
#include "platform-mc/sensor_manager.hpp"
#include "test/test_instance_id.hpp"

#include <endian.h>

#include <boost/asio/io_context.hpp>
#include <sdbusplus/asio/connection.hpp>
#include <sdbusplus/async.hpp>
#include <sdeventplus/event.hpp>

#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <ranges>
#include <set>
#include <stdexcept>
#include <type_traits>
#include <utility>

#ifdef ENABLE_NST
#include <nst/definitions.hpp>
#endif

#include <gmock/gmock-matchers.h>
#include <gtest/gtest.h>

using namespace pldm::platform_mc;
const uint8_t localEid = 0x08;

namespace
{

using pldm::platform_mc::oem_nvidia::EntityId;
using pldm::platform_mc::oem_nvidia::entityInterfaces;
using pldm::platform_mc::oem_nvidia::InventoryManager;
using pldm::platform_mc::oem_nvidia::overallSystemInterface;

/** The platform's system inventory, shared by every terminus. */
std::string& systemInventoryPath()
{
    return InventoryManager::get().systemInventoryPath;
}

/** The inventory objects the last scan matched to @a terminus. */
std::vector<InventoryManager::Inventory>& inventoriesOf(Terminus& terminus)
{
    return InventoryManager::get().terminusData[terminus.getTid()].inventories;
}

/** The parent_chassis of the inventory objects matched to @a terminus. */
InventoryManager::ParentMap& inventoryParentsOf(Terminus& terminus)
{
    return InventoryManager::get()
        .terminusData[terminus.getTid()]
        .inventoryParents;
}

/** Add an association (container entity, children) for @a containerId to the
 *  terminus's entity tree, as an Entity Association PDR would. */
void addAssociation(
    Terminus& terminus, ContainerID containerId,
    const std::pair<EntityInfo, std::set<EntityInfo>>& association)
{
    std::vector<EntityId> children(association.second.begin(),
                                   association.second.end());
    InventoryManager::get()
        .entityTree(terminus.getTid())
        .add(containerId, EntityId{association.first}, children);
}

/** The inventory @a entityInfo associates with: its own, else the closest
 *  ancestor's, else the system inventory. */
std::vector<std::string> findInventory(Terminus& terminus,
                                       const EntityInfo& entityInfo)
{
    return InventoryManager::get().findInventory(terminus.getTid(),
                                                 EntityId{entityInfo});
}

} // namespace

// An sdbusplus::asio::connection always keeps one fd-watch completion
// armed (read_immediate() posts it, read_wait() arms the socket wait).
// For the process-lifetime client connection
// (DBusHandler::getAsioConnection()), boost::asio's recycling allocator
// keeps that handler's block cached in thread-local storage, which
// LeakSanitizer reports at exit. These are one-shot, per-connection
// allocations, not growth leaks. The patterns anchor to the two fd-watch
// frames rather than asio's generic handler allocator so that genuinely
// leaked completion handlers elsewhere in the binary still get reported.
extern "C" const char* __lsan_default_suppressions()
{
    return "leak:sdbusplus::asio::connection::read_immediate\n"
           "leak:sdbusplus::asio::connection::read_wait\n";
}

template <typename Sender>
auto syncWaitWithDbusIo(Sender&& sender)
{
    using Result = decltype(stdexec::sync_wait(std::forward<Sender>(sender)));
    using ResultValue = typename Result::value_type;

    auto& io = pldm::utils::DBusHandler::getAsioConnection()->get_io_context();
    io.restart();

    exec::async_scope scope;
    std::exception_ptr operationException;
    Result result;
    bool done = false;

    auto captureError = [&](auto&& error) {
        using Error = std::decay_t<decltype(error)>;
        if constexpr (std::is_same_v<Error, std::exception_ptr>)
        {
            operationException = error;
        }
        else if constexpr (std::is_base_of_v<std::exception, Error>)
        {
            operationException =
                std::make_exception_ptr(std::forward<decltype(error)>(error));
        }
        else
        {
            operationException = std::make_exception_ptr(std::runtime_error(
                "Sender completed with an unexpected "
                "error type"));
        }
        done = true;
    };

    try
    {
        scope.spawn(
            std::forward<Sender>(sender) | stdexec::then([&](auto&&... values) {
                result.emplace(
                    ResultValue{std::forward<decltype(values)>(values)...});
                done = true;
            }) | stdexec::upon_error(captureError) |
                stdexec::upon_stopped([&] { done = true; }),
            exec::default_task_context<void>(stdexec::inline_scheduler{}));

        while (true)
        {
            io.run_for(std::chrono::milliseconds(1));
            io.restart();
            if (done)
            {
                break;
            }
        }

        stdexec::sync_wait(scope.on_empty());
    }
    catch (...)
    {
        operationException = std::current_exception();
    }

    if (operationException)
    {
        std::rethrow_exception(operationException);
    }

    return result;
}

static void waitForRefreshAssociationsTask(Terminus& terminus)
{
    if (!terminus.refreshAssociationsTaskHandle.has_value())
    {
        return;
    }

    auto& rcOpt = std::get<1>(*terminus.refreshAssociationsTaskHandle);
    auto& io = pldm::utils::DBusHandler::getAsioConnection()->get_io_context();
    for (size_t attempt = 0; attempt < 1000 && !rcOpt.has_value(); ++attempt)
    {
        io.run_for(std::chrono::milliseconds(1));
        io.restart();
    }

    const bool completed = rcOpt.has_value();
    terminus.refreshAssociationsTaskHandle.reset();
    EXPECT_TRUE(completed);
}

class TerminusTest : public testing::Test
{
  protected:
    TerminusTest() :
        bus(pldm::utils::DBusHandler::getBus()),
        event(sdeventplus::Event::get_default()),
        reqHandler(nullptr, event, instanceIdDb, false, seconds(1), 2,
                   milliseconds(100)),
        terminusManager(event, reqHandler, instanceIdDb, termini, localEid,
                        nullptr),
        sensorManager(event, terminusManager, termini, nullptr),
        platformManager(terminusManager, termini)
    {
        // Entity topology and inventory live in the process-wide
        // InventoryManager; start every test from a clean one.
        InventoryManager::get().reset();
    }

    void runEventLoopForMilliseconds(uint64_t msec)
    {
        uint64_t t0 = 0;
        uint64_t t1 = 0;
        uint64_t usec = msec * 1000;
        uint64_t elapsed = 0;
        sd_event_now(event.get(), CLOCK_MONOTONIC, &t0);
        do
        {
            sd_event_run(event.get(), usec - elapsed);
            sd_event_now(event.get(), CLOCK_MONOTONIC, &t1);
            elapsed = t1 - t0;
        } while (elapsed < usec);
    }

    void setupResponsesForDiscoverTerminus()
    {
        auto rc = terminusManager.clearQueuedResponses();
        EXPECT_EQ(rc, PLDM_SUCCESS);

        std::vector<uint8_t> getTidResp0{0x00, PLDM_BASE, PLDM_GET_TID,
                                         PLDM_SUCCESS, 0x00};
        rc = terminusManager.enqueueResponse(getTidResp0);
        EXPECT_EQ(rc, PLDM_SUCCESS);

        std::vector<uint8_t> setTidResp0{0x00, PLDM_BASE, PLDM_SET_TID,
                                         PLDM_SUCCESS};
        rc = terminusManager.enqueueResponse(setTidResp0);
        EXPECT_EQ(rc, PLDM_SUCCESS);

        // support pldm type0 and type2
        std::vector<uint8_t> getPldmTypesResp0{
            0x00, PLDM_BASE, 0x04, 0x00, 0x05, 0x00,
            0x00, 0x00,      0x00, 0x00, 0x00, 0x00};
        rc = terminusManager.enqueueResponse(getPldmTypesResp0);
        EXPECT_EQ(rc, PLDM_SUCCESS);

        std::vector<uint8_t> getTerminusUidResp0{
            0x00, PLDM_PLATFORM, PLDM_GET_TERMINUS_UID,
            PLDM_ERROR_UNSUPPORTED_PLDM_CMD};
        rc = terminusManager.enqueueResponse(getTerminusUidResp0);
        EXPECT_EQ(rc, PLDM_SUCCESS);
    }

    void setupResponsesForInitTerminus()
    {
        auto rc = terminusManager.clearQueuedResponses();
        EXPECT_EQ(rc, PLDM_SUCCESS);

        std::vector<uint8_t> eventMessageBufferSizeResp0{
            0x00, PLDM_PLATFORM, PLDM_EVENT_MESSAGE_BUFFER_SIZE,
            PLDM_ERROR_UNSUPPORTED_PLDM_CMD};
        rc = terminusManager.enqueueResponse(eventMessageBufferSizeResp0);
        EXPECT_EQ(rc, PLDM_SUCCESS);

        std::vector<uint8_t> eventMessageSupportedResp0{
            0x00, PLDM_PLATFORM, PLDM_EVENT_MESSAGE_SUPPORTED,
            PLDM_ERROR_UNSUPPORTED_PLDM_CMD};
        rc = terminusManager.enqueueResponse(eventMessageSupportedResp0);
        EXPECT_EQ(rc, PLDM_SUCCESS);

        std::vector<uint8_t> getPDRRepositoryInfoResp0{
            0x00, PLDM_PLATFORM, PLDM_GET_PDR_REPOSITORY_INFO,
            PLDM_ERROR_UNSUPPORTED_PLDM_CMD};
        rc = terminusManager.enqueueResponse(getPDRRepositoryInfoResp0);
        EXPECT_EQ(rc, PLDM_SUCCESS);

        std::vector<uint8_t> getPdrResp0{
            0x00,
            PLDM_PLATFORM,
            PLDM_GET_PDR,
            PLDM_SUCCESS,
            0x00,
            0x00,
            0x00,
            0x00, // nextRecordHandle
            0x00,
            0x00,
            0x00,
            0x00, // nextDataTransferHandle
            0x05, // startAndEnd
            71,
            0,    // responseCount (PDR = 10 header + 61 body)
            0x00,
            0x00,
            0x00,
            0x01,                        // record handle
            0x01,                        // PDRHeaderVersion
            PLDM_NUMERIC_SENSOR_PDR,     // PDRType
            0x00,
            0x00,                        // recordChangeNumber
            61,
            0,                           // dataLength (body = 61 bytes)
            0x00,
            0x00,                        // PLDMTerminusHandle
            0x01,
            0x00,                        // sensorID=1
            PLDM_ENTITY_POWER_SUPPLY,
            0,                           // entityType=Power Supply(120)
            1,
            0,                           // entityInstanceNumber
            0x1,
            0x0,                         // containerID=1
            PLDM_NO_INIT,                // sensorInit
            false,                       // sensorAuxiliaryNamesPDR
            PLDM_SENSOR_UNIT_DEGRESS_C,  // baseUnit(2)=degrees C
            0,                           // unitModifier = 0
            0,                           // rateUnit
            0,                           // baseOEMUnitHandle
            0,                           // auxUnit
            0,                           // auxUnitModifier
            0,                           // auxRateUnit
            0,                           // rel
            0,                           // auxOEMUnitHandle
            true,                        // isLinear
            PLDM_SENSOR_DATA_SIZE_UINT8, // sensorDataSize
            0,
            0,
            0xc0,
            0x3f, // resolution=1.5
            0,
            0,
            0x80,
            0x3f, // offset=1.0
            0,
            0,    // accuracy
            0,    // plusTolerance
            0,    // minusTolerance
            2,    // hysteresis
            0,    // supportedThresholds
            0,    // thresholdAndHysteresisVolatility
            0,
            0,
            0x80,
            0x3f, // stateTransitionInterval=1.0
            0,
            0,
            0x80,
            0x3f,                          // updateInterval=1.0
            255,                           // maxReadable
            0,                             // minReadable
            PLDM_RANGE_FIELD_FORMAT_UINT8, // rangeFieldFormat
            0,                             // rangeFieldsupport
            0,                             // nominalValue
            0,                             // normalMax
            0,                             // normalMin
            0,                             // warningHigh
            0,                             // warningLow
            0,                             // criticalHigh
            0,                             // criticalLow
            0,                             // fatalHigh
            0,                             // fatalLow
            0,
            0,
            0 // padding (body = 61 bytes)
        };
        rc = terminusManager.enqueueResponse(getPdrResp0);
        EXPECT_EQ(rc, PLDM_SUCCESS);
    }

    void setupResponsesForStartPolling()
    {
        auto rc = terminusManager.clearQueuedResponses();
        EXPECT_EQ(rc, PLDM_SUCCESS);

        std::vector<uint8_t> getSensorReadingResp0{
            0x00,
            PLDM_PLATFORM,
            PLDM_GET_SENSOR_READING,
            PLDM_SUCCESS,
            PLDM_SENSOR_DATA_SIZE_UINT8,
            PLDM_SENSOR_ENABLED,
            PLDM_NO_EVENT_GENERATION,
            PLDM_SENSOR_NORMAL,
            PLDM_SENSOR_NORMAL,
            PLDM_SENSOR_NORMAL,
            0x12};
        rc = terminusManager.enqueueResponse(getSensorReadingResp0);
        EXPECT_EQ(rc, PLDM_SUCCESS);
        rc = terminusManager.enqueueResponse(getSensorReadingResp0);
        EXPECT_EQ(rc, PLDM_SUCCESS);
        rc = terminusManager.enqueueResponse(getSensorReadingResp0);
        EXPECT_EQ(rc, PLDM_SUCCESS);
    }

    sdbusplus::bus_t& bus;
    sdeventplus::Event event;
    TestInstanceIdDb instanceIdDb;
    pldm::requester::Handler<pldm::requester::Request> reqHandler;
    pldm::platform_mc::MockTerminusManager terminusManager;
    pldm::platform_mc::SensorManager sensorManager;
    pldm::platform_mc::PlatformManager platformManager;
    std::map<pldm::tid_t, std::shared_ptr<pldm::platform_mc::Terminus>> termini;
};

static void sealAndRewind(sdbusplus::message::message& msg)
{
    EXPECT_GE(sd_bus_message_seal(msg.get(), 0, 0), 0);
    EXPECT_GE(sd_bus_message_rewind(msg.get(), true), 0);
}

static std::vector<uint8_t> makeEntityAssociationPdr()
{
    std::vector<uint8_t> pdr(
        sizeof(pldm_pdr_hdr) + sizeof(pldm_pdr_entity_association), 0);
    auto* hdr = reinterpret_cast<pldm_pdr_hdr*>(pdr.data());
    hdr->record_handle = 4;
    hdr->version = 1;
    hdr->type = PLDM_PDR_ENTITY_ASSOCIATION;
    hdr->record_change_num = 0;
    hdr->length = pdr.size() - sizeof(pldm_pdr_hdr);

    auto* assoc = reinterpret_cast<pldm_pdr_entity_association*>(
        pdr.data() + sizeof(pldm_pdr_hdr));
    assoc->container_id = 1;
    assoc->association_type = PLDM_ENTITY_ASSOCIAION_PHYSICAL;
    assoc->container.entity_type = PLDM_ENTITY_SYSTEM_CHASSIS;
    assoc->container.entity_instance_num = 1;
    assoc->container.entity_container_id = 0;
    assoc->num_children = 1;
    assoc->children[0].entity_type = PLDM_ENTITY_POWER_SUPPLY;
    assoc->children[0].entity_instance_num = 1;
    assoc->children[0].entity_container_id = 1;
    return pdr;
}

/* Build an effecter aux-name PDR carrying a caller-supplied "en" name, so a
 * test can drive the aux-name-based unit dispatch in NumericEffecter's ctor.
 * Multibyte fields are written in protocol (little-endian) order rather than
 * host order, so the bytes are the same on any build host. */
static std::vector<uint8_t> makeNamedAuxNamePdr(
    uint16_t effecterId, uint8_t pdrType, std::string_view name)
{
    std::vector<uint8_t> names{
        1,             // nameStringCount
        'e', 'n', 0x00 // name language tag: "en"
    };
    for (char ch : name)
    {
        names.push_back(0x00); // UTF16-BE high byte
        names.push_back(static_cast<uint8_t>(ch));
    }
    names.push_back(0x00); // UTF16-BE NUL terminator
    names.push_back(0x00);

    std::vector<uint8_t> pdr(
        sizeof(pldm_effecter_aux_name_pdr) + names.size() - 1, 0);
    auto* aux = reinterpret_cast<pldm_effecter_aux_name_pdr*>(pdr.data());
    aux->hdr.record_handle = htole32(6);
    aux->hdr.version = 1;
    aux->hdr.type = pdrType;
    aux->hdr.record_change_num = htole16(0);
    aux->hdr.length =
        htole16(static_cast<uint16_t>(pdr.size() - sizeof(pldm_pdr_hdr)));
    aux->terminus_handle = htole16(1);
    aux->effecter_id = htole16(effecterId);
    aux->effecter_count = 1;
    memcpy(aux->effecter_names, names.data(), names.size());
    return pdr;
}

static std::vector<uint8_t> makeAuxNamePdr(uint16_t effecterId, uint8_t pdrType)
{
    return makeNamedAuxNamePdr(effecterId, pdrType, "A");
}

/* Build a compact (wire-format) numeric effecter PDR byte vector.
 * decode_numeric_effecter_pdr_data() expects each variable-width field
 * (max_settable, min_settable, range fields) to occupy exactly the number
 * of bytes indicated by effecter_data_size / range_field_format, NOT the
 * full sizeof(union_effecter_data_size) = 8 bytes used by the C struct. */
static std::vector<uint8_t> serializeNumericEffecterPdr(
    const pldm_numeric_effecter_value_pdr& pdr)
{
    /* Build payload bytes separately so we can compute hdr.length. */
    std::vector<uint8_t> payload;
    auto pu8 = [&](uint8_t x) { payload.push_back(x); };
    auto ple16 = [&](uint16_t x) {
        payload.push_back(x & 0xFF);
        payload.push_back((x >> 8) & 0xFF);
    };
    auto ple32 = [&](uint32_t x) {
        payload.push_back(x & 0xFF);
        payload.push_back((x >> 8) & 0xFF);
        payload.push_back((x >> 16) & 0xFF);
        payload.push_back((x >> 24) & 0xFF);
    };
    auto ple64 = [&](uint64_t x) {
        ple32(static_cast<uint32_t>(x & 0xFFFFFFFF));
        ple32(static_cast<uint32_t>(x >> 32));
    };
    auto plef32 = [&](float x) {
        uint32_t bits;
        memcpy(&bits, &x, 4);
        ple32(bits);
    };

    ple16(pdr.terminus_handle);
    ple16(pdr.effecter_id);
    ple16(pdr.entity_type);
    ple16(pdr.entity_instance);
    ple16(pdr.container_id);
    ple16(pdr.effecter_semantic_id);
    pu8(pdr.effecter_init);
    pu8(pdr.effecter_auxiliary_names);
    pu8(pdr.base_unit);
    pu8(static_cast<uint8_t>(pdr.unit_modifier));
    pu8(pdr.rate_unit);
    pu8(pdr.base_oem_unit_handle);
    pu8(pdr.aux_unit);
    pu8(static_cast<uint8_t>(pdr.aux_unit_modifier));
    pu8(pdr.aux_rate_unit);
    pu8(pdr.aux_oem_unit_handle);
    pu8(pdr.is_linear);
    pu8(pdr.effecter_data_size);
    plef32(pdr.resolution);
    plef32(pdr.offset);
    ple16(pdr.accuracy);
    pu8(pdr.plus_tolerance);
    pu8(pdr.minus_tolerance);
    plef32(pdr.state_transition_interval);
    plef32(pdr.transition_interval);

    /* Variable-width effecter data (max_settable, min_settable). */
    auto appendEff = [&](const union_effecter_data_size& d) {
        switch (pdr.effecter_data_size)
        {
            case PLDM_EFFECTER_DATA_SIZE_UINT8:
                pu8(d.value_u8);
                break;
            case PLDM_EFFECTER_DATA_SIZE_SINT8:
                pu8(static_cast<uint8_t>(d.value_s8));
                break;
            case PLDM_EFFECTER_DATA_SIZE_UINT16:
                ple16(d.value_u16);
                break;
            case PLDM_EFFECTER_DATA_SIZE_SINT16:
                ple16(static_cast<uint16_t>(d.value_s16));
                break;
            case PLDM_EFFECTER_DATA_SIZE_UINT32:
                ple32(d.value_u32);
                break;
            case PLDM_EFFECTER_DATA_SIZE_SINT32:
                ple32(static_cast<uint32_t>(d.value_s32));
                break;
            case PLDM_EFFECTER_DATA_SIZE_UINT64:
                ple64(d.value_u64);
                break;
            case PLDM_EFFECTER_DATA_SIZE_SINT64:
                ple64(static_cast<uint64_t>(d.value_s64));
                break;
            default:
                break;
        }
    };
    appendEff(pdr.max_settable);
    appendEff(pdr.min_settable);

    pu8(pdr.range_field_format);
    pu8(pdr.range_field_support.byte);

    /* Variable-width range fields. */
    auto appendRng = [&](const union_range_field_format& d) {
        switch (pdr.range_field_format)
        {
            case PLDM_RANGE_FIELD_FORMAT_UINT8:
                pu8(d.value_u8);
                break;
            case PLDM_RANGE_FIELD_FORMAT_SINT8:
                pu8(static_cast<uint8_t>(d.value_s8));
                break;
            case PLDM_RANGE_FIELD_FORMAT_UINT16:
                ple16(d.value_u16);
                break;
            case PLDM_RANGE_FIELD_FORMAT_SINT16:
                ple16(static_cast<uint16_t>(d.value_s16));
                break;
            case PLDM_RANGE_FIELD_FORMAT_UINT32:
                ple32(d.value_u32);
                break;
            case PLDM_RANGE_FIELD_FORMAT_SINT32:
                ple32(static_cast<uint32_t>(d.value_s32));
                break;
            case PLDM_RANGE_FIELD_FORMAT_REAL32:
                plef32(d.value_f32);
                break;
            case PLDM_RANGE_FIELD_FORMAT_UINT64:
                ple64(d.value_u64);
                break;
            case PLDM_RANGE_FIELD_FORMAT_SINT64:
                ple64(static_cast<uint64_t>(d.value_s64));
                break;
            default:
                break;
        }
    };
    appendRng(pdr.nominal_value);
    appendRng(pdr.normal_max);
    appendRng(pdr.normal_min);
    appendRng(pdr.rated_max);
    appendRng(pdr.rated_min);

    /* Prepend the 10-byte PDR header (record_handle, version, type,
     * record_change_num, length) where length = payload byte count. */
    std::vector<uint8_t> v;
    auto hu8 = [&](uint8_t x) { v.push_back(x); };
    auto hle16 = [&](uint16_t x) {
        v.push_back(x & 0xFF);
        v.push_back((x >> 8) & 0xFF);
    };
    auto hle32 = [&](uint32_t x) {
        v.push_back(x & 0xFF);
        v.push_back((x >> 8) & 0xFF);
        v.push_back((x >> 16) & 0xFF);
        v.push_back((x >> 24) & 0xFF);
    };
    hle32(pdr.hdr.record_handle);
    hu8(pdr.hdr.version);
    hu8(pdr.hdr.type);
    hle16(pdr.hdr.record_change_num);
    hle16(static_cast<uint16_t>(payload.size()));
    v.insert(v.end(), payload.begin(), payload.end());
    return v;
}

static std::vector<uint8_t> makeNumericEffecterPdr(uint16_t effecterId,
                                                   bool withAuxName)
{
    pldm_numeric_effecter_value_pdr pdr{};
    pdr.hdr.record_handle = 7;
    pdr.hdr.version = 1;
    pdr.hdr.type = PLDM_NUMERIC_EFFECTER_PDR;
    pdr.hdr.record_change_num = 0;
    pdr.terminus_handle = 1;
    pdr.effecter_id = effecterId;
    pdr.entity_type = PLDM_ENTITY_SYS_BOARD;
    pdr.entity_instance = 1;
    pdr.container_id = 1;
    pdr.effecter_semantic_id = 1;
    pdr.effecter_init = PLDM_NO_INIT;
    pdr.effecter_auxiliary_names = withAuxName;
    pdr.base_unit = PLDM_SENSOR_UNIT_NONE;
    pdr.unit_modifier = 0;
    pdr.is_linear = true;
    pdr.effecter_data_size = PLDM_EFFECTER_DATA_SIZE_UINT8;
    pdr.max_settable.value_u8 = 100;
    pdr.min_settable.value_u8 = 0;
    pdr.range_field_format = PLDM_RANGE_FIELD_FORMAT_UINT8;
    pdr.range_field_support.byte = 0x1F;
    pdr.nominal_value.value_u8 = 50;
    pdr.normal_max.value_u8 = 60;
    pdr.normal_min.value_u8 = 40;
    pdr.rated_max.value_u8 = 70;
    pdr.rated_min.value_u8 = 30;
    return serializeNumericEffecterPdr(pdr);
}

static constexpr float pcieLinkMaskTransitionIntervalSec = 0.05f;
/* 48 significant bits: SegmentCtlrId * 8 + RpId. */
static constexpr uint64_t pcieLinkMaskSupportedMask = 0x0000FFFFFFFFFFFFULL;

/* SatMC PCIe root-port link-enable mask effecter: base unit Bits + entity
 * PCI Express Bus + an aux name containing "PCIeRPLinkCtrl" is what makes
 * NumericEffecter's ctor set trackOperationalState. */
static std::vector<uint8_t> makePcieLinkMaskEffecterPdr(uint16_t effecterId)
{
    pldm_numeric_effecter_value_pdr pdr{};
    pdr.hdr.record_handle = effecterId;
    pdr.hdr.version = 1;
    pdr.hdr.type = PLDM_NUMERIC_EFFECTER_PDR;
    pdr.hdr.record_change_num = 0;
    pdr.terminus_handle = 1;
    pdr.effecter_id = effecterId;
    pdr.entity_type = PLDM_ENTITY_PCI_EXPRESS_BUS;
    pdr.entity_instance = 0;
    pdr.container_id = 3;
    pdr.effecter_semantic_id = 0;
    pdr.effecter_init = PLDM_NO_INIT;
    pdr.effecter_auxiliary_names = true;
    pdr.base_unit = PLDM_SENSOR_UNIT_BITS;
    pdr.unit_modifier = 0;
    pdr.is_linear = true;
    pdr.effecter_data_size = PLDM_EFFECTER_DATA_SIZE_UINT64;
    pdr.resolution = 1.0f;
    pdr.offset = 0.0f;
    pdr.transition_interval = pcieLinkMaskTransitionIntervalSec;
    pdr.max_settable.value_u64 = pcieLinkMaskSupportedMask;
    pdr.min_settable.value_u64 = 0;
    pdr.range_field_format = PLDM_RANGE_FIELD_FORMAT_UINT64;
    pdr.range_field_support.byte = 0x00;
    return serializeNumericEffecterPdr(pdr);
}

static std::vector<uint8_t> makeNumericEffecterPdrVariant(
    uint16_t effecterId, uint8_t effecterDataSize, uint8_t rangeFieldFormat)
{
    pldm_numeric_effecter_value_pdr pdr{};
    pdr.hdr.record_handle = effecterId;
    pdr.hdr.version = 1;
    pdr.hdr.type = PLDM_NUMERIC_EFFECTER_PDR;
    pdr.hdr.record_change_num = 0;
    pdr.terminus_handle = 1;
    pdr.effecter_id = effecterId;
    pdr.entity_type = PLDM_ENTITY_SYS_BOARD;
    pdr.entity_instance = 1;
    pdr.container_id = 1;
    pdr.effecter_semantic_id = 1;
    pdr.effecter_init = PLDM_NO_INIT;
    pdr.effecter_auxiliary_names = false;
    pdr.base_unit = PLDM_SENSOR_UNIT_NONE;
    pdr.unit_modifier = 0;
    pdr.is_linear = true;
    pdr.effecter_data_size = effecterDataSize;

    switch (effecterDataSize)
    {
        case PLDM_EFFECTER_DATA_SIZE_UINT8:
            pdr.max_settable.value_u8 = 200;
            pdr.min_settable.value_u8 = 5;
            break;
        case PLDM_EFFECTER_DATA_SIZE_SINT8:
            pdr.max_settable.value_s8 = 100;
            pdr.min_settable.value_s8 = -100;
            break;
        case PLDM_EFFECTER_DATA_SIZE_UINT16:
            pdr.max_settable.value_u16 = 2000;
            pdr.min_settable.value_u16 = 10;
            break;
        case PLDM_EFFECTER_DATA_SIZE_SINT16:
            pdr.max_settable.value_s16 = 1000;
            pdr.min_settable.value_s16 = -1000;
            break;
        case PLDM_EFFECTER_DATA_SIZE_UINT32:
            pdr.max_settable.value_u32 = 200000;
            pdr.min_settable.value_u32 = 100;
            break;
        case PLDM_EFFECTER_DATA_SIZE_SINT32:
            pdr.max_settable.value_s32 = 100000;
            pdr.min_settable.value_s32 = -100000;
            break;
        case PLDM_EFFECTER_DATA_SIZE_UINT64:
            pdr.max_settable.value_u64 = 2000000;
            pdr.min_settable.value_u64 = 1000;
            break;
        case PLDM_EFFECTER_DATA_SIZE_SINT64:
            pdr.max_settable.value_s64 = 1000000;
            pdr.min_settable.value_s64 = -1000000;
            break;
        default:
            break;
    }

    pdr.range_field_format = rangeFieldFormat;
    pdr.range_field_support.byte = 0x1F;
    switch (rangeFieldFormat)
    {
        case PLDM_RANGE_FIELD_FORMAT_UINT8:
            pdr.nominal_value.value_u8 = 50;
            pdr.normal_max.value_u8 = 60;
            pdr.normal_min.value_u8 = 40;
            pdr.rated_max.value_u8 = 70;
            pdr.rated_min.value_u8 = 30;
            break;
        case PLDM_RANGE_FIELD_FORMAT_SINT8:
            pdr.nominal_value.value_s8 = 10;
            pdr.normal_max.value_s8 = 20;
            pdr.normal_min.value_s8 = -20;
            pdr.rated_max.value_s8 = 30;
            pdr.rated_min.value_s8 = -30;
            break;
        case PLDM_RANGE_FIELD_FORMAT_UINT16:
            pdr.nominal_value.value_u16 = 500;
            pdr.normal_max.value_u16 = 600;
            pdr.normal_min.value_u16 = 400;
            pdr.rated_max.value_u16 = 700;
            pdr.rated_min.value_u16 = 300;
            break;
        case PLDM_RANGE_FIELD_FORMAT_SINT16:
            pdr.nominal_value.value_s16 = 100;
            pdr.normal_max.value_s16 = 200;
            pdr.normal_min.value_s16 = -200;
            pdr.rated_max.value_s16 = 300;
            pdr.rated_min.value_s16 = -300;
            break;
        case PLDM_RANGE_FIELD_FORMAT_UINT32:
            pdr.nominal_value.value_u32 = 50000;
            pdr.normal_max.value_u32 = 60000;
            pdr.normal_min.value_u32 = 40000;
            pdr.rated_max.value_u32 = 70000;
            pdr.rated_min.value_u32 = 30000;
            break;
        case PLDM_RANGE_FIELD_FORMAT_SINT32:
            pdr.nominal_value.value_s32 = 10000;
            pdr.normal_max.value_s32 = 20000;
            pdr.normal_min.value_s32 = -20000;
            pdr.rated_max.value_s32 = 30000;
            pdr.rated_min.value_s32 = -30000;
            break;
        case PLDM_RANGE_FIELD_FORMAT_REAL32:
            pdr.nominal_value.value_f32 = 12.5f;
            pdr.normal_max.value_f32 = 20.5f;
            pdr.normal_min.value_f32 = -20.5f;
            pdr.rated_max.value_f32 = 30.5f;
            pdr.rated_min.value_f32 = -30.5f;
            break;
        case PLDM_RANGE_FIELD_FORMAT_UINT64:
            pdr.nominal_value.value_u64 = 500000;
            pdr.normal_max.value_u64 = 600000;
            pdr.normal_min.value_u64 = 400000;
            pdr.rated_max.value_u64 = 700000;
            pdr.rated_min.value_u64 = 300000;
            break;
        case PLDM_RANGE_FIELD_FORMAT_SINT64:
            pdr.nominal_value.value_s64 = 100000;
            pdr.normal_max.value_s64 = 200000;
            pdr.normal_min.value_s64 = -200000;
            pdr.rated_max.value_s64 = 300000;
            pdr.rated_min.value_s64 = -300000;
            break;
        default:
            break;
    }

    return serializeNumericEffecterPdr(pdr);
}

static void appendCString(std::vector<uint8_t>& buffer, const char* value)
{
    while (*value != '\0')
    {
        buffer.push_back(static_cast<uint8_t>(*value++));
    }
    buffer.push_back(0);
}

static void appendUtf16BeCString(std::vector<uint8_t>& buffer,
                                 const char* value)
{
    while (*value != '\0')
    {
        buffer.push_back(0);
        buffer.push_back(static_cast<uint8_t>(*value++));
    }
    buffer.push_back(0);
    buffer.push_back(0);
}

static void updatePdrLength(std::vector<uint8_t>& pdr)
{
    auto* hdr = reinterpret_cast<pldm_pdr_hdr*>(pdr.data());
    hdr->length = pdr.size() - sizeof(pldm_pdr_hdr);
}

static std::vector<uint8_t> makeOemPdr()
{
    std::vector<uint8_t> pdr(sizeof(pldm_oem_pdr) + 3, 0);
    auto* oem = reinterpret_cast<pldm_oem_pdr*>(pdr.data());
    oem->hdr.record_handle = 8;
    oem->hdr.version = 1;
    oem->hdr.type = PLDM_OEM_PDR;
    oem->hdr.record_change_num = 0;
    oem->hdr.length = pdr.size() - sizeof(pldm_pdr_hdr);
    oem->vendor_iana = 0x1234;
    oem->ome_record_id = 1;
    oem->data_length = 3;
    oem->vendor_specific_data[0] = 0xAA;
    oem->vendor_specific_data[1] = 0xBB;
    oem->vendor_specific_data[2] = 0xCC;
    return pdr;
}

static std::vector<uint8_t> makeNvidiaEnergyCountOemPdr(uint16_t sensorId)
{
    pldm_oem_energycount_numeric_sensor_value_pdr energyPdr{};
    energyPdr.terminus_handle = 1;
    energyPdr.nvidia_oem_pdr_type = 3; // NVIDIA_OEM_PDR_TYPE_SENSOR_ENERGYCOUNT
    energyPdr.sensor_id = sensorId;
    energyPdr.entity_type = PLDM_ENTITY_POWER_SUPPLY;
    energyPdr.entity_instance_num = 1;
    energyPdr.container_id = 1;
    energyPdr.sensor_auxiliary_names_pdr = false;
    energyPdr.base_unit = PLDM_SENSOR_UNIT_WATTS;
    energyPdr.unit_modifier = 0;
    energyPdr.sensor_data_size = PLDM_SENSOR_DATA_SIZE_UINT16;
    energyPdr.update_interval = 1.0f;
    energyPdr.max_readable.value_u16 = 1000;
    energyPdr.min_readable.value_u16 = 1;

    std::vector<uint8_t> pdr(sizeof(pldm_oem_pdr) + sizeof(energyPdr) - 1, 0);
    auto* oem = reinterpret_cast<pldm_oem_pdr*>(pdr.data());
    oem->hdr.record_handle = 9;
    oem->hdr.version = 1;
    oem->hdr.type = PLDM_OEM_PDR;
    oem->hdr.record_change_num = 0;
    oem->hdr.length = pdr.size() - sizeof(pldm_pdr_hdr);
    oem->vendor_iana = 0x1647;
    oem->ome_record_id = 1;
    oem->data_length = sizeof(energyPdr) - 1;
    memcpy(oem->vendor_specific_data, &energyPdr, sizeof(energyPdr));
    return pdr;
}

static std::vector<uint8_t> makeZeroLengthOemPdr()
{
    std::vector<uint8_t> pdr(sizeof(pldm_oem_pdr), 0);
    auto* oem = reinterpret_cast<pldm_oem_pdr*>(pdr.data());
    oem->hdr.record_handle = 10;
    oem->hdr.version = 1;
    oem->hdr.type = PLDM_OEM_PDR;
    oem->hdr.record_change_num = 0;
    oem->hdr.length = pdr.size() - sizeof(pldm_pdr_hdr);
    oem->vendor_iana = 0x4321;
    oem->ome_record_id = 2;
    oem->data_length = 0;
    return pdr;
}

static std::vector<uint8_t> makeSensorAuxNamePdr(uint16_t sensorId)
{
    std::vector<uint8_t> pdr{
        0x0,
        0x0,
        0x0,
        0x1,                             // record handle
        0x1,                             // PDRHeaderVersion
        PLDM_SENSOR_AUXILIARY_NAMES_PDR, // PDRType
        0x0,
        0x0,                             // recordChangeNumber
        0x9,
        0x0,                             // dataLength
        0x0,
        0x0,                             // terminus handle
        static_cast<uint8_t>(sensorId & 0xFF),
        static_cast<uint8_t>((sensorId >> 8) & 0xFF),
        0x1, // sensor count
        0x1, // name string count
        'e',
        'n',
        0x0, // language tag
        0x0,
        'S',
        0x0,
        0x0 // UTF16-BE "S"
    };
    return pdr;
}

static std::vector<uint8_t> makeZeroCountSensorAuxNamePdr(uint16_t sensorId)
{
    std::vector<uint8_t> pdr{
        0x0,
        0x0,
        0x0,
        0x23,                            // record handle
        0x1,                             // PDRHeaderVersion
        PLDM_SENSOR_AUXILIARY_NAMES_PDR, // PDRType
        0x0,
        0x0,                             // recordChangeNumber
        0x0,
        0x0,                             // dataLength
        0x0,
        0x0,                             // terminus handle
        static_cast<uint8_t>(sensorId & 0xFF),
        static_cast<uint8_t>((sensorId >> 8) & 0xFF),
        0x0 // sensor count
    };
    updatePdrLength(pdr);
    return pdr;
}

static std::vector<uint8_t> makeEmptyCompositeSensorAuxNamePdr(
    uint16_t sensorId)
{
    std::vector<uint8_t> pdr{
        0x0,
        0x0,
        0x0,
        0x24,                            // record handle
        0x1,                             // PDRHeaderVersion
        PLDM_SENSOR_AUXILIARY_NAMES_PDR, // PDRType
        0x0,
        0x0,                             // recordChangeNumber
        0x0,
        0x0,                             // dataLength
        0x0,
        0x0,                             // terminus handle
        static_cast<uint8_t>(sensorId & 0xFF),
        static_cast<uint8_t>((sensorId >> 8) & 0xFF),
        0x2 // sensor count
    };

    pdr.push_back(0x0);
    pdr.push_back(0x1);
    appendCString(pdr, "en");
    appendUtf16BeCString(pdr, "DIMM1");

    updatePdrLength(pdr);
    return pdr;
}

static std::vector<uint8_t> makeMultiSensorAuxNamePdr(uint16_t sensorId)
{
    std::vector<uint8_t> pdr{
        0x0,
        0x0,
        0x0,
        0x21,                            // record handle
        0x1,                             // PDRHeaderVersion
        PLDM_SENSOR_AUXILIARY_NAMES_PDR, // PDRType
        0x0,
        0x0,                             // recordChangeNumber
        0x0,
        0x0,                             // dataLength
        0x0,
        0x0,                             // terminus handle
        static_cast<uint8_t>(sensorId & 0xFF),
        static_cast<uint8_t>((sensorId >> 8) & 0xFF),
        0x2 // sensor count
    };

    pdr.push_back(0x2);
    appendCString(pdr, "en");
    appendUtf16BeCString(pdr, "CPU0");
    appendCString(pdr, "fr");
    appendUtf16BeCString(pdr, "UC0");

    pdr.push_back(0x1);
    appendCString(pdr, "en");
    appendUtf16BeCString(pdr, "DIMM0");

    updatePdrLength(pdr);
    return pdr;
}

static std::vector<uint8_t> makeInvalidSensorAuxNamePdr(uint16_t sensorId)
{
    auto pdr = makeSensorAuxNamePdr(sensorId);
    pdr[pdr.size() - 4] = 0xDC;
    pdr[pdr.size() - 3] = 0x00;
    pdr[pdr.size() - 2] = 0x00;
    pdr[pdr.size() - 1] = 0x00;
    return pdr;
}

static std::vector<uint8_t> makeMultiEffecterAuxNamePdr(uint16_t effecterId)
{
    std::vector<uint8_t> pdr{
        0x0,
        0x0,
        0x0,
        0x22,                              // record handle
        0x1,                               // PDRHeaderVersion
        PLDM_EFFECTER_AUXILIARY_NAMES_PDR, // PDRType
        0x0,
        0x0,                               // recordChangeNumber
        0x0,
        0x0,                               // dataLength
        0x0,
        0x0,                               // terminus handle
        static_cast<uint8_t>(effecterId & 0xFF),
        static_cast<uint8_t>((effecterId >> 8) & 0xFF),
        0x2 // effecter count
    };

    pdr.push_back(0x2);
    appendCString(pdr, "en");
    appendUtf16BeCString(pdr, "PowerCap");
    appendCString(pdr, "es");
    appendUtf16BeCString(pdr, "Potencia");

    pdr.push_back(0x1);
    appendCString(pdr, "en");
    appendUtf16BeCString(pdr, "Throttle");

    updatePdrLength(pdr);
    return pdr;
}

static std::vector<uint8_t> makeInvalidEffecterAuxNamePdr(uint16_t effecterId)
{
    auto pdr = makeAuxNamePdr(effecterId, PLDM_EFFECTER_AUXILIARY_NAMES_PDR);
    pdr[pdr.size() - 4] = 0xDC;
    pdr[pdr.size() - 3] = 0x00;
    pdr[pdr.size() - 2] = 0x00;
    pdr[pdr.size() - 1] = 0x00;
    return pdr;
}

static std::vector<uint8_t> makeZeroCountEffecterAuxNamePdr(uint16_t effecterId)
{
    std::vector<uint8_t> pdr{
        0x0,
        0x0,
        0x0,
        0x25,                              // record handle
        0x1,                               // PDRHeaderVersion
        PLDM_EFFECTER_AUXILIARY_NAMES_PDR, // PDRType
        0x0,
        0x0,                               // recordChangeNumber
        0x0,
        0x0,                               // dataLength
        0x0,
        0x0,                               // terminus handle
        static_cast<uint8_t>(effecterId & 0xFF),
        static_cast<uint8_t>((effecterId >> 8) & 0xFF),
        0x0 // effecter count
    };
    updatePdrLength(pdr);
    return pdr;
}

// Fixed sensor auxiliary-names PDR header (through sensor_count) with no name
// data appended; used to build malformed/truncated PDRs in the negative tests.
static std::vector<uint8_t> makeSensorAuxNameHeader(uint16_t sensorId,
                                                    uint8_t sensorCount)
{
    return std::vector<uint8_t>{
        0x0,
        0x0,
        0x0,
        0x21,                            // record handle
        0x1,                             // PDRHeaderVersion
        PLDM_SENSOR_AUXILIARY_NAMES_PDR, // PDRType
        0x0,
        0x0,                             // recordChangeNumber
        0x0,
        0x0,                             // dataLength
        0x0,
        0x0,                             // terminus handle
        static_cast<uint8_t>(sensorId & 0xFF),
        static_cast<uint8_t>((sensorId >> 8) & 0xFF),
        sensorCount};
}

// Fixed effecter auxiliary-names PDR header (through effecter_count), no name
// data appended; used to build malformed/truncated PDRs in the negative tests.
static std::vector<uint8_t> makeEffecterAuxNameHeader(uint16_t effecterId,
                                                      uint8_t effecterCount)
{
    return std::vector<uint8_t>{
        0x0,
        0x0,
        0x0,
        0x25,                              // record handle
        0x1,                               // PDRHeaderVersion
        PLDM_EFFECTER_AUXILIARY_NAMES_PDR, // PDRType
        0x0,
        0x0,                               // recordChangeNumber
        0x0,
        0x0,                               // dataLength
        0x0,
        0x0,                               // terminus handle
        static_cast<uint8_t>(effecterId & 0xFF),
        static_cast<uint8_t>((effecterId >> 8) & 0xFF),
        effecterCount};
}

static std::vector<uint8_t> makeEmptyCompositeEffecterAuxNamePdr(
    uint16_t effecterId)
{
    std::vector<uint8_t> pdr{
        0x0,
        0x0,
        0x0,
        0x26,                              // record handle
        0x1,                               // PDRHeaderVersion
        PLDM_EFFECTER_AUXILIARY_NAMES_PDR, // PDRType
        0x0,
        0x0,                               // recordChangeNumber
        0x0,
        0x0,                               // dataLength
        0x0,
        0x0,                               // terminus handle
        static_cast<uint8_t>(effecterId & 0xFF),
        static_cast<uint8_t>((effecterId >> 8) & 0xFF),
        0x2 // effecter count
    };

    pdr.push_back(0x0);
    pdr.push_back(0x1);
    appendCString(pdr, "en");
    appendUtf16BeCString(pdr, "Throttle");

    updatePdrLength(pdr);
    return pdr;
}

static std::vector<uint8_t> makeStateSensorPdr(
    uint16_t sensorId, uint16_t entityType, uint16_t stateSetId,
    bool hasAuxNames)
{
    return {
        0x0,
        0x0,
        0x0,
        0x1, // record handle
        0x1, // PDRHeaderVersion
        PLDM_STATE_SENSOR_PDR,
        0x0,
        0x0,  // recordChangeNumber
        0x0,
        0x11, // dataLength
        0,
        0,    // PLDMTerminusHandle
        static_cast<uint8_t>(sensorId & 0xFF),
        static_cast<uint8_t>((sensorId >> 8) & 0xFF),
        static_cast<uint8_t>(entityType & 0xFF),
        static_cast<uint8_t>((entityType >> 8) & 0xFF),
        1,
        0,                                 // entityInstance
        0x1,
        0x0,                               // containerID
        PLDM_NO_INIT,
        static_cast<uint8_t>(hasAuxNames), // sensorAuxiliaryNamesPDR
        1,                                 // compositeSensorCount
        static_cast<uint8_t>(stateSetId & 0xFF),
        static_cast<uint8_t>((stateSetId >> 8) & 0xFF),
        0x1, // possibleStatesSize
        0x3  // possibleStates
    };
}

static std::vector<uint8_t> makeStateEffecterPdr(
    uint16_t effecterId, uint16_t entityType, uint16_t stateSetId)
{
    return {
        0x0,
        0x0,
        0x0,
        0x1, // record handle
        0x1, // PDRHeaderVersion
        PLDM_STATE_EFFECTER_PDR,
        0x0,
        0x0,  // recordChangeNumber
        0x0,
        0x13, // dataLength
        0,
        0,    // PLDMTerminusHandle
        static_cast<uint8_t>(effecterId & 0xFF),
        static_cast<uint8_t>((effecterId >> 8) & 0xFF),
        static_cast<uint8_t>(entityType & 0xFF),
        static_cast<uint8_t>((entityType >> 8) & 0xFF),
        1,
        0,     // entityInstance
        0x1,
        0x0,   // containerID
        0x0,
        0x0,   // effecterSemanticID
        PLDM_NO_INIT,
        false, // effecterDescriptionPDR
        1,     // compositeEffecterCount
        static_cast<uint8_t>(stateSetId & 0xFF),
        static_cast<uint8_t>((stateSetId >> 8) & 0xFF),
        0x1, // possibleStatesSize
        0x7  // possibleStates
    };
}

static std::shared_ptr<pldm_numeric_sensor_value_pdr>
    makeNumericSensorValuePdrStruct(
        uint16_t sensorId, uint16_t entityType = PLDM_ENTITY_SYS_BOARD,
        uint16_t entityInstance = 1, uint16_t containerId = 1)
{
    auto pdr = std::make_shared<pldm_numeric_sensor_value_pdr>();
    pdr->sensor_id = sensorId;
    pdr->entity_type = entityType;
    pdr->entity_instance_num = entityInstance;
    pdr->container_id = containerId;
    pdr->base_unit = PLDM_SENSOR_UNIT_DEGRESS_C;
    pdr->sensor_data_size = PLDM_SENSOR_DATA_SIZE_UINT8;
    pdr->max_readable.value_u8 = 100;
    pdr->min_readable.value_u8 = 0;
    pdr->hysteresis.value_u8 = 1;
    pdr->supported_thresholds.byte = 0;
    pdr->range_field_support.byte = 0;
    pdr->range_field_format = PLDM_RANGE_FIELD_FORMAT_UINT8;
    pdr->resolution = 1.0f;
    pdr->offset = 0.0f;
    pdr->update_interval = 1.0f;
    return pdr;
}

static std::shared_ptr<pldm_numeric_effecter_value_pdr>
    makeNumericEffecterValuePdrStruct(
        uint16_t effecterId, uint16_t entityType = PLDM_ENTITY_SYS_BOARD,
        uint16_t entityInstance = 1, uint16_t containerId = 1)
{
    auto pdr = std::make_shared<pldm_numeric_effecter_value_pdr>();
    pdr->effecter_id = effecterId;
    pdr->entity_type = entityType;
    pdr->entity_instance = entityInstance;
    pdr->container_id = containerId;
    pdr->base_unit = PLDM_SENSOR_UNIT_NONE;
    pdr->effecter_data_size = PLDM_EFFECTER_DATA_SIZE_UINT8;
    pdr->max_settable.value_u8 = 100;
    pdr->min_settable.value_u8 = 0;
    pdr->range_field_format = PLDM_RANGE_FIELD_FORMAT_UINT8;
    pdr->range_field_support.byte = 0x1F;
    pdr->nominal_value.value_u8 = 50;
    pdr->normal_max.value_u8 = 60;
    pdr->normal_min.value_u8 = 40;
    pdr->rated_max.value_u8 = 70;
    pdr->rated_min.value_u8 = 30;
    return pdr;
}

static StateSetInfo makeSimpleStateSetInfo()
{
    StateSetData healthStateData =
        std::make_tuple(static_cast<uint16_t>(PLDM_STATESET_ID_HEALTHSTATE),
                        PossibleStates{PLDM_STATESET_HEALTH_STATE_NORMAL,
                                       PLDM_STATESET_HEALTH_STATE_CRITICAL});
    return std::make_tuple(EntityInfo{1, PLDM_ENTITY_SYS_BOARD, 1},
                           std::vector<StateSetData>{healthStateData});
}

template <typename T>
static std::vector<uint8_t> structToBytes(const T& input)
{
    std::vector<uint8_t> bytes(sizeof(T), 0);
    memcpy(bytes.data(), &input, sizeof(T));
    return bytes;
}

static std::vector<uint8_t> makeGetNumericEffecterValueResp(
    uint8_t effecterDataSize, pldm_effecter_oper_state operState,
    uint8_t completionCode = PLDM_SUCCESS)
{
    union_effecter_data_size pending{};
    union_effecter_data_size present{};
    size_t payloadLen = PLDM_GET_NUMERIC_EFFECTER_VALUE_MIN_RESP_BYTES;

    switch (effecterDataSize)
    {
        case PLDM_EFFECTER_DATA_SIZE_UINT8:
            pending.value_u8 = 10;
            present.value_u8 = 20;
            break;
        case PLDM_EFFECTER_DATA_SIZE_SINT8:
            pending.value_s8 = -10;
            present.value_s8 = 20;
            break;
        case PLDM_EFFECTER_DATA_SIZE_UINT16:
            pending.value_u16 = 1000;
            present.value_u16 = 2000;
            payloadLen += 2;
            break;
        case PLDM_EFFECTER_DATA_SIZE_SINT16:
            pending.value_s16 = -1000;
            present.value_s16 = 2000;
            payloadLen += 2;
            break;
        case PLDM_EFFECTER_DATA_SIZE_UINT32:
            pending.value_u32 = 100000;
            present.value_u32 = 200000;
            payloadLen += 6;
            break;
        case PLDM_EFFECTER_DATA_SIZE_SINT32:
            pending.value_s32 = -100000;
            present.value_s32 = 200000;
            payloadLen += 6;
            break;
        case PLDM_EFFECTER_DATA_SIZE_UINT64:
            pending.value_u64 = 1000000;
            present.value_u64 = 2000000;
            payloadLen += 14;
            break;
        case PLDM_EFFECTER_DATA_SIZE_SINT64:
        default:
            pending.value_s64 = -1000000;
            present.value_s64 = 2000000;
            payloadLen += 14;
            break;
    }

    std::vector<uint8_t> response(sizeof(pldm_msg_hdr) + payloadLen, 0);
    auto* responseMsg = reinterpret_cast<pldm_msg*>(response.data());
    auto rc = encode_get_numeric_effecter_value_resp(
        0, completionCode, effecterDataSize, operState,
        reinterpret_cast<uint8_t*>(&pending),
        reinterpret_cast<uint8_t*>(&present), responseMsg, payloadLen);
    EXPECT_EQ(PLDM_SUCCESS, rc);
    return response;
}

static std::vector<uint8_t> makeSetNumericEffecterValueResp(
    uint8_t completionCode = PLDM_SUCCESS)
{
    std::vector<uint8_t> response(
        sizeof(pldm_msg_hdr) + PLDM_SET_NUMERIC_EFFECTER_VALUE_RESP_BYTES, 0);
    auto* responseMsg = reinterpret_cast<pldm_msg*>(response.data());
    auto rc = encode_set_numeric_effecter_value_resp(
        0, completionCode, responseMsg,
        PLDM_SET_NUMERIC_EFFECTER_VALUE_RESP_BYTES);
    EXPECT_EQ(PLDM_SUCCESS, rc);
    return response;
}

static StateSetInfo makeSingleStateSetInfo(EntityType entityType,
                                           uint16_t stateSetId)
{
    StateSetData stateData =
        std::make_tuple(stateSetId, PossibleStates{0, 1, 2, 3, 4, 5, 6, 7});
    return std::make_tuple(EntityInfo{1, entityType, 1},
                           std::vector<StateSetData>{stateData});
}

static StateSetInfo makeDebugStateSetInfo(EntityType entityType,
                                          size_t compositeCount = 6)
{
    std::vector<StateSetData> stateSets;
    stateSets.reserve(compositeCount);
    for (size_t i = 0; i < compositeCount; ++i)
    {
        stateSets.emplace_back(
            static_cast<uint16_t>(PLDM_NVIDIA_OEM_STATE_SET_DEBUG_STATE),
            PossibleStates{PLDM_STATE_SET_DEBUG_STATE_DISABLED,
                           PLDM_STATE_SET_DEBUG_STATE_ENABLED,
                           PLDM_STATE_SET_DEBUG_STATE_OFFLINE});
    }
    return std::make_tuple(EntityInfo{1, entityType, 1}, stateSets);
}

/* A state set ID that no state set class implements, so the state set
 * factory rejects it. */
static constexpr uint16_t unsupportedStateSetId = 0xFFF0;

/* Build a composite state sensor or state effecter PDR as a device sends
 * it, with one composite entry per state set ID. Each entry supports
 * states 1 to 3. */
static std::vector<uint8_t> makeCompositeStatePdr(
    uint8_t pdrType, uint16_t id, const std::vector<uint16_t>& stateSetIds)
{
    std::vector<uint8_t> pdr;
    const auto u8 = [&pdr](uint8_t value) { pdr.push_back(value); };
    const auto le16 = [&pdr](uint16_t value) {
        pdr.push_back(value & 0xFF);
        pdr.push_back(value >> 8);
    };
    const auto le32 = [&le16](uint32_t value) {
        le16(value & 0xFFFF);
        le16(value >> 16);
    };

    le32(1); // record handle
    u8(1);   // PDR header version
    u8(pdrType);
    le16(0); // record change number
    le16(0); // data length, set below
    le16(0); // terminus handle
    le16(id);
    le16(PLDM_ENTITY_SYS_BOARD);
    le16(1); // entity instance
    le16(1); // container ID
    if (pdrType == PLDM_STATE_EFFECTER_PDR)
    {
        le16(0); // effecter semantic ID
    }
    u8(PLDM_NO_INIT);
    u8(0); // no auxiliary names or description PDR
    u8(static_cast<uint8_t>(stateSetIds.size()));
    for (const uint16_t stateSetId : stateSetIds)
    {
        le16(stateSetId);
        u8(1);    // possible states size
        u8(0x0E); // states 1 to 3
    }

    updatePdrLength(pdr);
    return pdr;
}

/* Six debug state set IDs, as in a valid remote debug PDR. */
static inline std::vector<uint16_t> debugStateSetIds()
{
    return std::vector<uint16_t>(
        oem_nvidia::OemRemoteDebugIntf::debugCompCount,
        static_cast<uint16_t>(PLDM_NVIDIA_OEM_STATE_SET_DEBUG_STATE));
}

/* Six state set IDs with the debug state set only at entry 0. */
static inline std::vector<uint16_t> debugThenOtherStateSetIds(uint16_t otherId)
{
    std::vector<uint16_t> ids(oem_nvidia::OemRemoteDebugIntf::debugCompCount,
                              otherId);
    ids[0] = PLDM_NVIDIA_OEM_STATE_SET_DEBUG_STATE;
    return ids;
}

TEST_F(TerminusTest, getPortInfoFromEMReturnsFailedWithoutEntriesCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000219");
    Terminus terminus(0x2A, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    auto rc = syncWaitWithDbusIo(terminus.getPortInfoFromEM(
        "/xyz/openbmc_project/inventory/system/chassis/cov219"));
    ASSERT_TRUE(rc.has_value());
    EXPECT_EQ(PLDM_FAILED, std::get<0>(*rc));
    EXPECT_TRUE(terminus.sensorPortInfoOverwriteTbl.empty());
}

TEST_F(TerminusTest,
       getInfoForNVSwitchFromEMReturnsFailedWithoutEntriesCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000021A");
    Terminus terminus(0x2B, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    auto rc = syncWaitWithDbusIo(terminus.getInfoForNVSwitchFromEM(
        "/xyz/openbmc_project/inventory/system/chassis/cov21A"));
    ASSERT_TRUE(rc.has_value());
    EXPECT_EQ(PLDM_FAILED, std::get<0>(*rc));
    EXPECT_EQ(nullptr, terminus.switchBandwidthSensor);
}

TEST_F(TerminusTest, supportedTypeTest)
{
    std::string uuid1("00000000-0000-0000-0000-000000000001");
    std::string uuid2("00000000-0000-0000-0000-000000000002");
    auto t1 = Terminus(1, 1 << PLDM_BASE, uuid1, terminusManager);
    auto t2 = Terminus(2, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid2,
                       terminusManager);

    EXPECT_EQ(true, t1.doesSupport(PLDM_BASE));
    EXPECT_EQ(false, t1.doesSupport(PLDM_PLATFORM));
    EXPECT_EQ(true, t2.doesSupport(PLDM_BASE));
    EXPECT_EQ(true, t2.doesSupport(PLDM_PLATFORM));
}

TEST_F(TerminusTest, getTidTest)
{
    const pldm::tid_t tid = 1;
    std::string uuid1("00000000-0000-0000-0000-000000000001");
    auto t1 = Terminus(tid, 1 << PLDM_BASE, uuid1, terminusManager);

    EXPECT_EQ(tid, t1.getTid());
}

TEST_F(TerminusTest, parseSensorAuxiliaryNamesPDRTest)
{
    std::string uuid1("00000000-0000-0000-0000-000000000001");
    auto t1 = Terminus(1, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid1,
                       terminusManager);
    std::vector<uint8_t> pdr1{
        0x0,
        0x0,
        0x0,
        0x1,                             // record handle
        0x1,                             // PDRHeaderVersion
        PLDM_SENSOR_AUXILIARY_NAMES_PDR, // PDRType
        0x0,
        0x0,                             // recordChangeNumber
        21,
        0,                               // dataLength
        0,
        0x0,                             // PLDMTerminusHandle
        0x1,
        0x0,                             // sensorID
        0x1,                             // sensorCount
        0x1,                             // nameStringCount
        'e',
        'n',
        0x0, // nameLanguageTag
        0x0,
        'T',
        0x0,
        'E',
        0x0,
        'M',
        0x0,
        'P',
        0x0,
        '1',
        0x0,
        0x0 // sensorName
    };

    std::vector<uint8_t> pdr2{
        0x0, 0x0, 0x0,
        0x1,                             // record handle
        0x1,                             // PDRHeaderVersion
        PLDM_SENSOR_AUXILIARY_NAMES_PDR, // PDRType
        0x0,
        0x0,                             // recordChangeNumber
        21,
        0,                               // dataLength
        0,
        0x0,                             // PLDMTerminusHandle
        0x2,
        0x0,                             // sensorID
        0x2,                             // sensorCount
                                         // sensor0
        0x0,                             // nameStringCount
                                         // sensor1
        0x1,                             // nameStringCount
        'e', 'n',
        0x0,                             // nameLanguageTag
        0x0, 'T', 0x0, 'E', 0x0, 'M', 0x0, 'P', 0x0, '2', 0x0,
        0x0                              // sensorName
    };

    t1.pdrs.emplace_back(pdr1);
    t1.pdrs.emplace_back(pdr2);
    auto rc = t1.parsePDRs();
    EXPECT_EQ(true, rc);

    auto sensorAuxNames = t1.getSensorAuxiliaryNames(0);
    EXPECT_EQ(nullptr, sensorAuxNames);

    sensorAuxNames = t1.getSensorAuxiliaryNames(1);
    EXPECT_NE(nullptr, sensorAuxNames);

    const auto& [sensorId, sensorCnt, names] = *sensorAuxNames;
    EXPECT_EQ(1, sensorId);
    EXPECT_EQ(1, sensorCnt);
    EXPECT_EQ(1, names.size());
    EXPECT_EQ(1, names[0].size());
    EXPECT_EQ("en", names[0][0].first);
    EXPECT_EQ("TEMP1", names[0][0].second);

    sensorAuxNames = t1.getSensorAuxiliaryNames(2);
    EXPECT_NE(nullptr, sensorAuxNames);

    const auto& [sensorId2, sensorCnt2, names2] = *sensorAuxNames;
    EXPECT_EQ(2, sensorId2);
    EXPECT_EQ(2, sensorCnt2);
    EXPECT_EQ(2, names2.size());
    EXPECT_EQ(0, names2[0].size());
    EXPECT_EQ(1, names2[1].size());
    EXPECT_EQ("en", names2[1][0].first);
    EXPECT_EQ("TEMP2", names2[1][0].second);
}

TEST_F(TerminusTest, parseAuxiliaryNamesLookupCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000163");
    Terminus terminus(0x63, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    std::vector<uint8_t> sensorAuxPdr{
        0x0, 0x0,  0x0, 0x1,  0x1, PLDM_SENSOR_AUXILIARY_NAMES_PDR,
        0x0, 0x0,  0x0, 0x0,  0x0, 0x0,
        0x1, 0x0,  0x1, 0x1,  'f', 'r',
        0x0, 0x00, 'T', 0x00, 'E', 0x00,
        'M', 0x00, 'P', 0x00, 0x00};
    auto sensorAuxNames = terminus.parseSensorAuxiliaryNamesPDR(sensorAuxPdr);
    ASSERT_NE(nullptr, sensorAuxNames);
    terminus.sensorAuxiliaryNamesTbl.emplace_back(sensorAuxNames);
    EXPECT_EQ(std::nullopt, terminus.getAuxNameForNumericSensor(0x1));

    std::vector<uint8_t> effecterAuxPdr{
        0x0, 0x0,  0x0, 0x1,  0x1, PLDM_EFFECTER_AUXILIARY_NAMES_PDR,
        0x0, 0x0,  0x0, 0x0,  0x0, 0x0,
        0x2, 0x0,  0x1, 0x1,  'e', 'n',
        0x0, 0x00, 'E', 0x00, 'F', 0x00,
        'F', 0x00, 0x00};
    auto effecterAuxNames =
        terminus.parseEffecterAuxiliaryNamesPDR(effecterAuxPdr);
    ASSERT_NE(nullptr, effecterAuxNames);
    const auto& [effecterId, effecterCount, names] = *effecterAuxNames;
    EXPECT_EQ(0x2, effecterId);
    EXPECT_EQ(1, effecterCount);
    ASSERT_EQ(1u, names.size());
    ASSERT_EQ(1u, names[0].size());
    EXPECT_EQ("EFF", names[0][0].second);
}

TEST_F(TerminusTest, parseAuxiliaryNamesInvalidUtf16Coverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000173");
    Terminus terminus(0x73, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    auto invalidSensorAuxPdr = makeInvalidSensorAuxNamePdr(0x173);
    auto invalidEffecterAuxPdr = makeInvalidEffecterAuxNamePdr(0x273);

    auto invalidSensorAuxNames =
        terminus.parseSensorAuxiliaryNamesPDR(invalidSensorAuxPdr);
    auto invalidEffecterAuxNames =
        terminus.parseEffecterAuxiliaryNamesPDR(invalidEffecterAuxPdr);

    ASSERT_NE(nullptr, invalidSensorAuxNames);
    EXPECT_EQ(0x173, std::get<0>(*invalidSensorAuxNames));
    EXPECT_EQ(1, std::get<1>(*invalidSensorAuxNames));
    ASSERT_EQ(1u, std::get<2>(*invalidSensorAuxNames).size());
    EXPECT_TRUE(std::get<2>(*invalidSensorAuxNames)[0].empty());

    ASSERT_NE(nullptr, invalidEffecterAuxNames);
    EXPECT_EQ(0x273, std::get<0>(*invalidEffecterAuxNames));
    EXPECT_EQ(1, std::get<1>(*invalidEffecterAuxNames));
    ASSERT_EQ(1u, std::get<2>(*invalidEffecterAuxNames).size());
    EXPECT_TRUE(std::get<2>(*invalidEffecterAuxNames)[0].empty());

    terminus.pdrs.emplace_back(std::move(invalidSensorAuxPdr));
    terminus.pdrs.emplace_back(std::move(invalidEffecterAuxPdr));
    EXPECT_TRUE(terminus.parsePDRs());
    ASSERT_EQ(1u, terminus.sensorAuxiliaryNamesTbl.size());
    ASSERT_EQ(1u, terminus.effecterAuxiliaryNamesTbl.size());
    EXPECT_TRUE(
        std::get<2>(*terminus.sensorAuxiliaryNamesTbl.front())[0].empty());
    EXPECT_TRUE(
        std::get<2>(*terminus.effecterAuxiliaryNamesTbl.front())[0].empty());
}

TEST_F(TerminusTest, parseSensorAuxiliaryNamesZeroCountCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000194");
    Terminus terminus(0x94, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    auto sensorAuxNames = terminus.parseSensorAuxiliaryNamesPDR(
        makeZeroCountSensorAuxNamePdr(static_cast<uint16_t>(0x194)));
    ASSERT_NE(nullptr, sensorAuxNames);
    EXPECT_EQ(0u, std::get<1>(*sensorAuxNames));
    EXPECT_TRUE(std::get<2>(*sensorAuxNames).empty());
}

TEST_F(TerminusTest, parseEffecterAuxiliaryNamesZeroCountCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000195");
    Terminus terminus(0x95, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    auto effecterAuxNames = terminus.parseEffecterAuxiliaryNamesPDR(
        makeZeroCountEffecterAuxNamePdr(static_cast<uint16_t>(0x295)));
    ASSERT_NE(nullptr, effecterAuxNames);
    EXPECT_EQ(0u, std::get<1>(*effecterAuxNames));
    EXPECT_TRUE(std::get<2>(*effecterAuxNames).empty());
}

TEST_F(TerminusTest, parseSensorAuxiliaryNamesEmptyCompositeCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000196");
    Terminus terminus(0x96, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    auto sensorAuxNames = terminus.parseSensorAuxiliaryNamesPDR(
        makeEmptyCompositeSensorAuxNamePdr(static_cast<uint16_t>(0x196)));
    ASSERT_NE(nullptr, sensorAuxNames);
    ASSERT_EQ(2u, std::get<2>(*sensorAuxNames).size());
    EXPECT_TRUE(std::get<2>(*sensorAuxNames).front().empty());
    ASSERT_EQ(1u, std::get<2>(*sensorAuxNames).back().size());
    EXPECT_EQ("DIMM1", std::get<2>(*sensorAuxNames).back().front().second);
}

TEST_F(TerminusTest, parseEffecterAuxiliaryNamesEmptyCompositeCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000197");
    Terminus terminus(0x97, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    auto effecterAuxNames = terminus.parseEffecterAuxiliaryNamesPDR(
        makeEmptyCompositeEffecterAuxNamePdr(static_cast<uint16_t>(0x297)));
    ASSERT_NE(nullptr, effecterAuxNames);
    ASSERT_EQ(2u, std::get<2>(*effecterAuxNames).size());
    EXPECT_TRUE(std::get<2>(*effecterAuxNames).front().empty());
    ASSERT_EQ(1u, std::get<2>(*effecterAuxNames).back().size());
    EXPECT_EQ("Throttle", std::get<2>(*effecterAuxNames).back().front().second);
}

TEST_F(TerminusTest, addNumericSensorTest)
{
    std::string uuid1("00000000-0000-0000-0000-000000000001");
    auto t1 = Terminus(1, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid1,
                       terminusManager);
    std::vector<uint8_t> pdr1{
        0x0,
        0x0,
        0x0,
        0x1,                             // record handle
        0x1,                             // PDRHeaderVersion
        PLDM_SENSOR_AUXILIARY_NAMES_PDR, // PDRType
        0x0,
        0x0,                             // recordChangeNumber
        21,
        0,                               // dataLength
        0,
        0x0,                             // PLDMTerminusHandle
        0x1,
        0x0,                             // sensorID
        0x1,                             // sensorCount
        0x1,                             // nameStringCount
        'e',
        'n',
        0x0, // nameLanguageTag
        0x0,
        'T',
        0x0,
        'E',
        0x0,
        'M',
        0x0,
        'P',
        0x0,
        '1',
        0x0,
        0x0 // sensorName
    };

    std::vector<uint8_t> pdr2{
        0x0,
        0x0,
        0x0,
        0x1,                         // record handle
        0x1,                         // PDRHeaderVersion
        PLDM_NUMERIC_SENSOR_PDR,     // PDRType
        0x0,
        0x0,                         // recordChangeNumber
        56,
        0,                           // dataLength
        0,
        0,                           // PLDMTerminusHandle
        0x1,
        0x0,                         // sensorID=1
        PLDM_ENTITY_POWER_SUPPLY,
        0,                           // entityType=Power Supply(120)
        1,
        0,                           // entityInstanceNumber
        0x1,
        0x0,                         // containerID=1
        PLDM_NO_INIT,                // sensorInit
        true,                        // sensorAuxiliaryNamesPDR
        PLDM_SENSOR_UNIT_DEGRESS_C,  // baseUnit(2)=degrees C
        0,                           // unitModifier
        0,                           // rateUnit
        0,                           // baseOEMUnitHandle
        0,                           // auxUnit
        0,                           // auxUnitModifier
        0,                           // auxRateUnit
        0,                           // rel
        0,                           // auxOEMUnitHandle
        true,                        // isLinear
        PLDM_SENSOR_DATA_SIZE_UINT8, // sensorDataSize
        0,
        0,
        0,
        0, // resolution
        0,
        0,
        0,
        0, // offset
        0,
        0, // accuracy
        0, // plusTolerance
        0, // minusTolerance
        0, // hysteresis
        0, // supportedThresholds
        0, // thresholdAndHysteresisVolatility
        0,
        0,
        0x80,
        0x3f, // stateTransitionInterval=1.0
        0,
        0,
        0x80,
        0x3f,                          // updateInterval=1.0
        255,                           // maxReadable
        0,                             // minReadable
        PLDM_RANGE_FIELD_FORMAT_UINT8, // rangeFieldFormat
        0,                             // rangeFieldsupport
        0,                             // nominalValue
        0,                             // normalMax
        0,                             // normalMin
        0,                             // warningHigh
        0,                             // warningLow
        0,                             // criticalHigh
        0,                             // criticalLow
        0,                             // fatalHigh
        0                              // fatalLow
    };

    t1.pdrs.emplace_back(pdr1);
    t1.pdrs.emplace_back(pdr2);
    auto rc = t1.parsePDRs();
    EXPECT_EQ(true, rc);
    EXPECT_EQ(1, t1.numericSensorPdrs.size());
    EXPECT_EQ(1, t1.numericSensors.size());
}

TEST_F(TerminusTest, parseNumericSensorPdrTest)
{
    std::string uuid1("00000000-0000-0000-0000-000000000001");
    auto t1 = Terminus(1, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid1,
                       terminusManager);
    std::vector<uint8_t> pdr1{
        0x0,
        0x0,
        0x0,
        0x1,                         // record handle
        0x1,                         // PDRHeaderVersion
        PLDM_NUMERIC_SENSOR_PDR,     // PDRType
        0x0,
        0x0,                         // recordChangeNumber
        56,
        0,                           // dataLength
        0,
        0,                           // PLDMTerminusHandle
        0x1,
        0x0,                         // sensorID=1
        PLDM_ENTITY_POWER_SUPPLY,
        0,                           // entityType=Power Supply(120)
        1,
        0,                           // entityInstanceNumber
        0x1,
        0x0,                         // containerID=1
        PLDM_NO_INIT,                // sensorInit
        false,                       // sensorAuxiliaryNamesPDR
        PLDM_SENSOR_UNIT_DEGRESS_C,  // baseUnit(2)=degrees C
        0,                           // unitModifier
        0,                           // rateUnit
        0,                           // baseOEMUnitHandle
        0,                           // auxUnit
        0,                           // auxUnitModifier
        0,                           // auxRateUnit
        0,                           // rel
        0,                           // auxOEMUnitHandle
        true,                        // isLinear
        PLDM_SENSOR_DATA_SIZE_UINT8, // sensorDataSize
        0,
        0,
        0,
        0, // resolution
        0,
        0,
        0,
        0, // offset
        0,
        0, // accuracy
        0, // plusTolerance
        0, // minusTolerance
        3, // hysteresis = 3
        0, // supportedThresholds
        0, // thresholdAndHysteresisVolatility
        0,
        0,
        0x80,
        0x3f, // stateTransitionInterval=1.0
        0,
        0,
        0x80,
        0x3f,                          // updateInterval=1.0
        255,                           // maxReadable
        0,                             // minReadable
        PLDM_RANGE_FIELD_FORMAT_UINT8, // rangeFieldFormat
        0,                             // rangeFieldsupport
        50,                            // nominalValue = 50
        60,                            // normalMax = 60
        40,                            // normalMin = 40
        70,                            // warningHigh = 70
        30,                            // warningLow = 30
        80,                            // criticalHigh = 80
        20,                            // criticalLow = 20
        90,                            // fatalHigh = 90
        10                             // fatalLow = 10
    };

    t1.pdrs.emplace_back(pdr1);
    auto rc = t1.parsePDRs();
    EXPECT_EQ(true, rc);
    EXPECT_EQ(1, t1.numericSensorPdrs.size());

    auto numericSensorPdrs = t1.numericSensorPdrs[0];
    EXPECT_EQ(1, numericSensorPdrs->sensor_id);
    EXPECT_EQ(PLDM_SENSOR_DATA_SIZE_UINT8, numericSensorPdrs->sensor_data_size);
    EXPECT_EQ(PLDM_ENTITY_POWER_SUPPLY, numericSensorPdrs->entity_type);
    EXPECT_EQ(2, numericSensorPdrs->base_unit);
    EXPECT_EQ(0.0, numericSensorPdrs->offset);
    EXPECT_EQ(3, numericSensorPdrs->hysteresis.value_u8);
    EXPECT_EQ(1.0, numericSensorPdrs->update_interval);
    EXPECT_EQ(255, numericSensorPdrs->max_readable.value_u8);
    EXPECT_EQ(0, numericSensorPdrs->min_readable.value_u8);
    EXPECT_EQ(PLDM_RANGE_FIELD_FORMAT_UINT8,
              numericSensorPdrs->range_field_format);
    EXPECT_EQ(0, numericSensorPdrs->range_field_support.byte);
    EXPECT_EQ(50, numericSensorPdrs->nominal_value.value_u8);
    EXPECT_EQ(60, numericSensorPdrs->normal_max.value_u8);
    EXPECT_EQ(40, numericSensorPdrs->normal_min.value_u8);
    EXPECT_EQ(70, numericSensorPdrs->warning_high.value_u8);
    EXPECT_EQ(30, numericSensorPdrs->warning_low.value_u8);
    EXPECT_EQ(80, numericSensorPdrs->critical_high.value_u8);
    EXPECT_EQ(20, numericSensorPdrs->critical_low.value_u8);
    EXPECT_EQ(90, numericSensorPdrs->fatal_high.value_u8);
    EXPECT_EQ(10, numericSensorPdrs->fatal_low.value_u8);
}

TEST_F(TerminusTest, parseNumericSensorPdrSint8Test)
{
    std::string uuid1("00000000-0000-0000-0000-000000000001");
    auto t1 = Terminus(1, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid1,
                       terminusManager);
    std::vector<uint8_t> pdr1{
        0x0,
        0x0,
        0x0,
        0x1,                           // record handle
        0x1,                           // PDRHeaderVersion
        PLDM_NUMERIC_SENSOR_PDR,       // PDRType
        0x0,
        0x0,                           // recordChangeNumber
        56,
        0,                             // dataLength
        0,
        0,                             // PLDMTerminusHandle
        0x1,
        0x0,                           // sensorID=1
        PLDM_ENTITY_POWER_SUPPLY,
        0,                             // entityType=Power Supply(120)
        1,
        0,                             // entityInstanceNumber
        0x1,
        0x0,                           // containerID=1
        PLDM_NO_INIT,                  // sensorInit
        false,                         // sensorAuxiliaryNamesPDR
        PLDM_SENSOR_UNIT_DEGRESS_C,    // baseUnit(2)=degrees C
        0,                             // unitModifier
        0,                             // rateUnit
        0,                             // baseOEMUnitHandle
        0,                             // auxUnit
        0,                             // auxUnitModifier
        0,                             // auxRateUnit
        0,                             // rel
        0,                             // auxOEMUnitHandle
        true,                          // isLinear
        PLDM_RANGE_FIELD_FORMAT_SINT8, // sensorDataSize
        0,
        0,
        0,
        0, // resolution
        0,
        0,
        0,
        0, // offset
        0,
        0, // accuracy
        0, // plusTolerance
        0, // minusTolerance
        3, // hysteresis = 3
        0, // supportedThresholds
        0, // thresholdAndHysteresisVolatility
        0,
        0,
        0x80,
        0x3f, // stateTransitionInterval=1.0
        0,
        0,
        0x80,
        0x3f,                          // updateInterval=1.0
        0x64,                          // maxReadable = 100
        0x9c,                          // minReadable = -100
        PLDM_RANGE_FIELD_FORMAT_SINT8, // rangeFieldFormat
        0,                             // rangeFieldsupport
        0,                             // nominalValue = 0
        5,                             // normalMax = 5
        0xfb,                          // normalMin = -5
        10,                            // warningHigh = 10
        0xf6,                          // warningLow = -10
        20,                            // criticalHigh = 20
        0xec,                          // criticalLow = -20
        30,                            // fatalHigh = 30
        0xe2                           // fatalLow = -30
    };

    t1.pdrs.emplace_back(pdr1);
    auto rc = t1.parsePDRs();
    EXPECT_EQ(true, rc);
    EXPECT_EQ(1, t1.numericSensorPdrs.size());

    auto numericSensorPdrs = t1.numericSensorPdrs[0];
    EXPECT_EQ(1, numericSensorPdrs->sensor_id);
    EXPECT_EQ(PLDM_SENSOR_DATA_SIZE_SINT8, numericSensorPdrs->sensor_data_size);
    EXPECT_EQ(PLDM_ENTITY_POWER_SUPPLY, numericSensorPdrs->entity_type);
    EXPECT_EQ(2, numericSensorPdrs->base_unit);
    EXPECT_EQ(0.0, numericSensorPdrs->offset);
    EXPECT_EQ(3, numericSensorPdrs->hysteresis.value_s8);
    EXPECT_EQ(1.0, numericSensorPdrs->update_interval);
    EXPECT_EQ(100, numericSensorPdrs->max_readable.value_s8);
    EXPECT_EQ(-100, numericSensorPdrs->min_readable.value_s8);
    EXPECT_EQ(PLDM_RANGE_FIELD_FORMAT_SINT8,
              numericSensorPdrs->range_field_format);
    EXPECT_EQ(0, numericSensorPdrs->range_field_support.byte);
    EXPECT_EQ(0, numericSensorPdrs->nominal_value.value_s8);
    EXPECT_EQ(5, numericSensorPdrs->normal_max.value_s8);
    EXPECT_EQ(-5, numericSensorPdrs->normal_min.value_s8);
    EXPECT_EQ(10, numericSensorPdrs->warning_high.value_s8);
    EXPECT_EQ(-10, numericSensorPdrs->warning_low.value_s8);
    EXPECT_EQ(20, numericSensorPdrs->critical_high.value_s8);
    EXPECT_EQ(-20, numericSensorPdrs->critical_low.value_s8);
    EXPECT_EQ(30, numericSensorPdrs->fatal_high.value_s8);
    EXPECT_EQ(-30, numericSensorPdrs->fatal_low.value_s8);
}

TEST_F(TerminusTest, parseNumericSensorPdrUint16Test)
{
    std::string uuid1("00000000-0000-0000-0000-000000000001");
    auto t1 = Terminus(1, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid1,
                       terminusManager);
    std::vector<uint8_t> pdr1{
        0x0,
        0x0,
        0x0,
        0x1,                          // record handle
        0x1,                          // PDRHeaderVersion
        PLDM_NUMERIC_SENSOR_PDR,      // PDRType
        0x0,
        0x0,                          // recordChangeNumber
        56,
        0,                            // dataLength
        0,
        0,                            // PLDMTerminusHandle
        0x1,
        0x0,                          // sensorID=1
        PLDM_ENTITY_POWER_SUPPLY,
        0,                            // entityType=Power Supply(120)
        1,
        0,                            // entityInstanceNumber
        0x1,
        0x0,                          // containerID=1
        PLDM_NO_INIT,                 // sensorInit
        false,                        // sensorAuxiliaryNamesPDR
        PLDM_SENSOR_UNIT_DEGRESS_C,   // baseUnit(2)=degrees C
        0,                            // unitModifier
        0,                            // rateUnit
        0,                            // baseOEMUnitHandle
        0,                            // auxUnit
        0,                            // auxUnitModifier
        0,                            // auxRateUnit
        0,                            // rel
        0,                            // auxOEMUnitHandle
        true,                         // isLinear
        PLDM_SENSOR_DATA_SIZE_UINT16, // sensorDataSize
        0,
        0,
        0,
        0, // resolution
        0,
        0,
        0,
        0, // offset
        0,
        0, // accuracy
        0, // plusTolerance
        0, // minusTolerance
        3,
        0, // hysteresis = 3
        0, // supportedThresholds
        0, // thresholdAndHysteresisVolatility
        0,
        0,
        0x80,
        0x3f, // stateTransitionInterval=1.0
        0,
        0,
        0x80,
        0x3f,                           // updateInterval=1.0
        0,
        0x10,                           // maxReadable = 4096
        0,
        0,                              // minReadable = 0
        PLDM_RANGE_FIELD_FORMAT_UINT16, // rangeFieldFormat
        0,                              // rangeFieldsupport
        0x88,
        0x13,                           // nominalValue = 5,000
        0x70,
        0x17,                           // normalMax = 6,000
        0xa0,
        0x0f,                           // normalMin = 4,000
        0x58,
        0x1b,                           // warningHigh = 7,000
        0xb8,
        0x0b,                           // warningLow = 3,000
        0x40,
        0x1f,                           // criticalHigh = 8,000
        0xd0,
        0x07,                           // criticalLow = 2,000
        0x28,
        0x23,                           // fatalHigh = 9,000
        0xe8,
        0x03                            // fatalLow = 1,000
    };

    t1.pdrs.emplace_back(pdr1);
    auto rc = t1.parsePDRs();
    EXPECT_EQ(true, rc);
    EXPECT_EQ(1, t1.numericSensorPdrs.size());

    auto numericSensorPdrs = t1.numericSensorPdrs[0];
    EXPECT_EQ(1, numericSensorPdrs->sensor_id);
    EXPECT_EQ(PLDM_SENSOR_DATA_SIZE_UINT16,
              numericSensorPdrs->sensor_data_size);
    EXPECT_EQ(PLDM_ENTITY_POWER_SUPPLY, numericSensorPdrs->entity_type);
    EXPECT_EQ(2, numericSensorPdrs->base_unit);
    EXPECT_EQ(0.0, numericSensorPdrs->offset);
    EXPECT_EQ(3, numericSensorPdrs->hysteresis.value_u16);
    EXPECT_EQ(1.0, numericSensorPdrs->update_interval);
    EXPECT_EQ(4096, numericSensorPdrs->max_readable.value_u16);
    EXPECT_EQ(0, numericSensorPdrs->min_readable.value_u16);
    EXPECT_EQ(PLDM_RANGE_FIELD_FORMAT_UINT16,
              numericSensorPdrs->range_field_format);
    EXPECT_EQ(0, numericSensorPdrs->range_field_support.byte);
    EXPECT_EQ(5000, numericSensorPdrs->nominal_value.value_u16);
    EXPECT_EQ(6000, numericSensorPdrs->normal_max.value_u16);
    EXPECT_EQ(4000, numericSensorPdrs->normal_min.value_u16);
    EXPECT_EQ(7000, numericSensorPdrs->warning_high.value_u16);
    EXPECT_EQ(3000, numericSensorPdrs->warning_low.value_u16);
    EXPECT_EQ(8000, numericSensorPdrs->critical_high.value_u16);
    EXPECT_EQ(2000, numericSensorPdrs->critical_low.value_u16);
    EXPECT_EQ(9000, numericSensorPdrs->fatal_high.value_u16);
    EXPECT_EQ(1000, numericSensorPdrs->fatal_low.value_u16);
}

TEST_F(TerminusTest, parseNumericSensorPdrSint16Test)
{
    std::string uuid1("00000000-0000-0000-0000-000000000001");
    auto t1 = Terminus(1, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid1,
                       terminusManager);
    std::vector<uint8_t> pdr1{
        0x0,
        0x0,
        0x0,
        0x1,                          // record handle
        0x1,                          // PDRHeaderVersion
        PLDM_NUMERIC_SENSOR_PDR,      // PDRType
        0x0,
        0x0,                          // recordChangeNumber
        56,
        0,                            // dataLength
        0,
        0,                            // PLDMTerminusHandle
        0x1,
        0x0,                          // sensorID=1
        PLDM_ENTITY_POWER_SUPPLY,
        0,                            // entityType=Power Supply(120)
        1,
        0,                            // entityInstanceNumber
        0x1,
        0x0,                          // containerID=1
        PLDM_NO_INIT,                 // sensorInit
        false,                        // sensorAuxiliaryNamesPDR
        PLDM_SENSOR_UNIT_DEGRESS_C,   // baseUnit(2)=degrees C
        0,                            // unitModifier
        0,                            // rateUnit
        0,                            // baseOEMUnitHandle
        0,                            // auxUnit
        0,                            // auxUnitModifier
        0,                            // auxRateUnit
        0,                            // rel
        0,                            // auxOEMUnitHandle
        true,                         // isLinear
        PLDM_SENSOR_DATA_SIZE_SINT16, // sensorDataSize
        0,
        0,
        0,
        0, // resolution
        0,
        0,
        0,
        0, // offset
        0,
        0, // accuracy
        0, // plusTolerance
        0, // minusTolerance
        3,
        0, // hysteresis
        0, // supportedThresholds
        0, // thresholdAndHysteresisVolatility
        0,
        0,
        0x80,
        0x3f, // stateTransitionInterval=1.0
        0,
        0,
        0x80,
        0x3f,                           // updateInterval=1.0
        0xe8,
        0x03,                           // maxReadable = 1000
        0x18,
        0xfc,                           // minReadable = -1000
        PLDM_RANGE_FIELD_FORMAT_SINT16, // rangeFieldFormat
        0,                              // rangeFieldsupport
        0,
        0,                              // nominalValue = 0
        0xf4,
        0x01,                           // normalMax = 500
        0x0c,
        0xfe,                           // normalMin = -500
        0xe8,
        0x03,                           // warningHigh = 1,000
        0x18,
        0xfc,                           // warningLow = -1,000
        0xd0,
        0x07,                           // criticalHigh = 2,000
        0x30,
        0xf8,                           // criticalLow = -2,000
        0xb8,
        0x0b,                           // fatalHigh = 3,000
        0x48,
        0xf4                            // fatalLow = -3,000
    };

    t1.pdrs.emplace_back(pdr1);
    auto rc = t1.parsePDRs();
    EXPECT_EQ(true, rc);
    EXPECT_EQ(1, t1.numericSensorPdrs.size());

    auto numericSensorPdrs = t1.numericSensorPdrs[0];
    EXPECT_EQ(1, numericSensorPdrs->sensor_id);
    EXPECT_EQ(PLDM_SENSOR_DATA_SIZE_SINT16,
              numericSensorPdrs->sensor_data_size);
    EXPECT_EQ(PLDM_ENTITY_POWER_SUPPLY, numericSensorPdrs->entity_type);
    EXPECT_EQ(2, numericSensorPdrs->base_unit);
    EXPECT_EQ(0.0, numericSensorPdrs->offset);
    EXPECT_EQ(3, numericSensorPdrs->hysteresis.value_s16);
    EXPECT_EQ(1.0, numericSensorPdrs->update_interval);
    EXPECT_EQ(1000, numericSensorPdrs->max_readable.value_s16);
    EXPECT_EQ(-1000, numericSensorPdrs->min_readable.value_s16);
    EXPECT_EQ(PLDM_RANGE_FIELD_FORMAT_SINT16,
              numericSensorPdrs->range_field_format);
    EXPECT_EQ(0, numericSensorPdrs->range_field_support.byte);
    EXPECT_EQ(0, numericSensorPdrs->nominal_value.value_s16);
    EXPECT_EQ(500, numericSensorPdrs->normal_max.value_s16);
    EXPECT_EQ(-500, numericSensorPdrs->normal_min.value_s16);
    EXPECT_EQ(1000, numericSensorPdrs->warning_high.value_s16);
    EXPECT_EQ(-1000, numericSensorPdrs->warning_low.value_s16);
    EXPECT_EQ(2000, numericSensorPdrs->critical_high.value_s16);
    EXPECT_EQ(-2000, numericSensorPdrs->critical_low.value_s16);
    EXPECT_EQ(3000, numericSensorPdrs->fatal_high.value_s16);
    EXPECT_EQ(-3000, numericSensorPdrs->fatal_low.value_s16);
}

TEST_F(TerminusTest, parseNumericSensorPdrUint32Test)
{
    std::string uuid1("00000000-0000-0000-0000-000000000001");
    auto t1 = Terminus(1, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid1,
                       terminusManager);
    std::vector<uint8_t> pdr1{
        0x0,
        0x0,
        0x0,
        0x1,                          // record handle
        0x1,                          // PDRHeaderVersion
        PLDM_NUMERIC_SENSOR_PDR,      // PDRType
        0x0,
        0x0,                          // recordChangeNumber
        56,
        0,                            // dataLength
        0,
        0,                            // PLDMTerminusHandle
        0x1,
        0x0,                          // sensorID=1
        PLDM_ENTITY_POWER_SUPPLY,
        0,                            // entityType=Power Supply(120)
        1,
        0,                            // entityInstanceNumber
        0x1,
        0x0,                          // containerID=1
        PLDM_NO_INIT,                 // sensorInit
        false,                        // sensorAuxiliaryNamesPDR
        PLDM_SENSOR_UNIT_DEGRESS_C,   // baseUnit(2)=degrees C
        0,                            // unitModifier
        0,                            // rateUnit
        0,                            // baseOEMUnitHandle
        0,                            // auxUnit
        0,                            // auxUnitModifier
        0,                            // auxRateUnit
        0,                            // rel
        0,                            // auxOEMUnitHandle
        true,                         // isLinear
        PLDM_SENSOR_DATA_SIZE_UINT32, // sensorDataSize
        0,
        0,
        0,
        0, // resolution
        0,
        0,
        0,
        0, // offset
        0,
        0, // accuracy
        0, // plusTolerance
        0, // minusTolerance
        3,
        0,
        0,
        0, // hysteresis
        0, // supportedThresholds
        0, // thresholdAndHysteresisVolatility
        0,
        0,
        0x80,
        0x3f, // stateTransitionInterval=1.0
        0,
        0,
        0x80,
        0x3f, // updateInterval=1.0
        0,
        0x10,
        0,
        0, // maxReadable = 4096
        0,
        0,
        0,
        0,                              // minReadable = 0
        PLDM_RANGE_FIELD_FORMAT_UINT32, // rangeFieldFormat
        0,                              // rangeFieldsupport
        0x40,
        0x4b,
        0x4c,
        0x00, // nominalValue = 5,000,000
        0x80,
        0x8d,
        0x5b,
        0x00, // normalMax = 6,000,000
        0x00,
        0x09,
        0x3d,
        0x00, // normalMin = 4,000,000
        0xc0,
        0xcf,
        0x6a,
        0x00, // warningHigh = 7,000,000
        0xc0,
        0xc6,
        0x2d,
        0x00, // warningLow = 3,000,000
        0x00,
        0x12,
        0x7a,
        0x00, // criticalHigh = 8,000,000
        0x80,
        0x84,
        0x1e,
        0x00, // criticalLow = 2,000,000
        0x40,
        0x54,
        0x89,
        0x00, // fatalHigh = 9,000,000
        0x40,
        0x42,
        0x0f,
        0x00 // fatalLow = 1,000,000
    };

    t1.pdrs.emplace_back(pdr1);
    auto rc = t1.parsePDRs();
    EXPECT_EQ(true, rc);
    EXPECT_EQ(1, t1.numericSensorPdrs.size());

    auto numericSensorPdrs = t1.numericSensorPdrs[0];
    EXPECT_EQ(1, numericSensorPdrs->sensor_id);
    EXPECT_EQ(PLDM_SENSOR_DATA_SIZE_UINT32,
              numericSensorPdrs->sensor_data_size);
    EXPECT_EQ(PLDM_ENTITY_POWER_SUPPLY, numericSensorPdrs->entity_type);
    EXPECT_EQ(2, numericSensorPdrs->base_unit);
    EXPECT_EQ(0.0, numericSensorPdrs->offset);
    EXPECT_EQ(3, numericSensorPdrs->hysteresis.value_u32);
    EXPECT_EQ(1.0, numericSensorPdrs->update_interval);
    EXPECT_EQ(4096, numericSensorPdrs->max_readable.value_u32);
    EXPECT_EQ(0, numericSensorPdrs->min_readable.value_u32);
    EXPECT_EQ(PLDM_RANGE_FIELD_FORMAT_UINT32,
              numericSensorPdrs->range_field_format);
    EXPECT_EQ(0, numericSensorPdrs->range_field_support.byte);
    EXPECT_EQ(5000000, numericSensorPdrs->nominal_value.value_u32);
    EXPECT_EQ(6000000, numericSensorPdrs->normal_max.value_u32);
    EXPECT_EQ(4000000, numericSensorPdrs->normal_min.value_u32);
    EXPECT_EQ(7000000, numericSensorPdrs->warning_high.value_u32);
    EXPECT_EQ(3000000, numericSensorPdrs->warning_low.value_u32);
    EXPECT_EQ(8000000, numericSensorPdrs->critical_high.value_u32);
    EXPECT_EQ(2000000, numericSensorPdrs->critical_low.value_u32);
    EXPECT_EQ(9000000, numericSensorPdrs->fatal_high.value_u32);
    EXPECT_EQ(1000000, numericSensorPdrs->fatal_low.value_u32);
}

TEST_F(TerminusTest, parseNumericSensorPdrSint32Test)
{
    std::string uuid1("00000000-0000-0000-0000-000000000001");
    auto t1 = Terminus(1, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid1,
                       terminusManager);
    std::vector<uint8_t> pdr1{
        0x0,
        0x0,
        0x0,
        0x1,                          // record handle
        0x1,                          // PDRHeaderVersion
        PLDM_NUMERIC_SENSOR_PDR,      // PDRType
        0x0,
        0x0,                          // recordChangeNumber
        56,
        0,                            // dataLength
        0,
        0,                            // PLDMTerminusHandle
        0x1,
        0x0,                          // sensorID=1
        PLDM_ENTITY_POWER_SUPPLY,
        0,                            // entityType=Power Supply(120)
        1,
        0,                            // entityInstanceNumber
        0x1,
        0x0,                          // containerID=1
        PLDM_NO_INIT,                 // sensorInit
        false,                        // sensorAuxiliaryNamesPDR
        PLDM_SENSOR_UNIT_DEGRESS_C,   // baseUnit(2)=degrees C
        0,                            // unitModifier
        0,                            // rateUnit
        0,                            // baseOEMUnitHandle
        0,                            // auxUnit
        0,                            // auxUnitModifier
        0,                            // auxRateUnit
        0,                            // rel
        0,                            // auxOEMUnitHandle
        true,                         // isLinear
        PLDM_SENSOR_DATA_SIZE_SINT32, // sensorDataSize
        0,
        0,
        0,
        0, // resolution
        0,
        0,
        0,
        0, // offset
        0,
        0, // accuracy
        0, // plusTolerance
        0, // minusTolerance
        3,
        0,
        0,
        0, // hysteresis
        0, // supportedThresholds
        0, // thresholdAndHysteresisVolatility
        0,
        0,
        0x80,
        0x3f, // stateTransitionInterval=1.0
        0,
        0,
        0x80,
        0x3f, // updateInterval=1.0
        0xa0,
        0x86,
        0x01,
        0x00, // maxReadable = 100000
        0x60,
        0x79,
        0xfe,
        0xff,                           // minReadable = -10000
        PLDM_RANGE_FIELD_FORMAT_SINT32, // rangeFieldFormat
        0,                              // rangeFieldsupport
        0,
        0,
        0,
        0, // nominalValue = 0
        0x20,
        0xa1,
        0x07,
        0x00, // normalMax = 500,000
        0xe0,
        0x5e,
        0xf8,
        0xff, // normalMin = -500,000
        0x40,
        0x42,
        0x0f,
        0x00, // warningHigh = 1,000,000
        0xc0,
        0xbd,
        0xf0,
        0xff, // warningLow = -1,000,000
        0x80,
        0x84,
        0x1e,
        0x00, // criticalHigh = 2,000,000
        0x80,
        0x7b,
        0xe1,
        0xff, // criticalLow = -2,000,000
        0xc0,
        0xc6,
        0x2d,
        0x00, // fatalHigh = 3,000,000
        0x40,
        0x39,
        0xd2,
        0xff // fatalLow = -3,000,000
    };

    t1.pdrs.emplace_back(pdr1);
    auto rc = t1.parsePDRs();
    EXPECT_EQ(true, rc);
    EXPECT_EQ(1, t1.numericSensorPdrs.size());

    auto numericSensorPdrs = t1.numericSensorPdrs[0];
    EXPECT_EQ(1, numericSensorPdrs->sensor_id);
    EXPECT_EQ(PLDM_SENSOR_DATA_SIZE_SINT32,
              numericSensorPdrs->sensor_data_size);
    EXPECT_EQ(PLDM_ENTITY_POWER_SUPPLY, numericSensorPdrs->entity_type);
    EXPECT_EQ(2, numericSensorPdrs->base_unit);
    EXPECT_EQ(0.0, numericSensorPdrs->offset);
    EXPECT_EQ(3, numericSensorPdrs->hysteresis.value_s32);
    EXPECT_EQ(1.0, numericSensorPdrs->update_interval);
    EXPECT_EQ(100000, numericSensorPdrs->max_readable.value_s32);
    EXPECT_EQ(-100000, numericSensorPdrs->min_readable.value_s32);
    EXPECT_EQ(PLDM_RANGE_FIELD_FORMAT_SINT32,
              numericSensorPdrs->range_field_format);
    EXPECT_EQ(0, numericSensorPdrs->range_field_support.byte);
    EXPECT_EQ(0, numericSensorPdrs->nominal_value.value_s32);
    EXPECT_EQ(500000, numericSensorPdrs->normal_max.value_s32);
    EXPECT_EQ(-500000, numericSensorPdrs->normal_min.value_s32);
    EXPECT_EQ(1000000, numericSensorPdrs->warning_high.value_s32);
    EXPECT_EQ(-1000000, numericSensorPdrs->warning_low.value_s32);
    EXPECT_EQ(2000000, numericSensorPdrs->critical_high.value_s32);
    EXPECT_EQ(-2000000, numericSensorPdrs->critical_low.value_s32);
    EXPECT_EQ(3000000, numericSensorPdrs->fatal_high.value_s32);
    EXPECT_EQ(-3000000, numericSensorPdrs->fatal_low.value_s32);
}

TEST_F(TerminusTest, parseNumericSensorPdrReal32Test)
{
    std::string uuid1("00000000-0000-0000-0000-000000000001");
    auto t1 = Terminus(1, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid1,
                       terminusManager);
    std::vector<uint8_t> pdr1{
        0x0,
        0x0,
        0x0,
        0x1,                          // record handle
        0x1,                          // PDRHeaderVersion
        PLDM_NUMERIC_SENSOR_PDR,      // PDRType
        0x0,
        0x0,                          // recordChangeNumber
        56,
        0,                            // dataLength
        0,
        0,                            // PLDMTerminusHandle
        0x1,
        0x0,                          // sensorID=1
        PLDM_ENTITY_POWER_SUPPLY,
        0,                            // entityType=Power Supply(120)
        1,
        0,                            // entityInstanceNumber
        0x1,
        0x0,                          // containerID=1
        PLDM_NO_INIT,                 // sensorInit
        false,                        // sensorAuxiliaryNamesPDR
        PLDM_SENSOR_UNIT_DEGRESS_C,   // baseUnit(2)=degrees C
        0,                            // unitModifier
        0,                            // rateUnit
        0,                            // baseOEMUnitHandle
        0,                            // auxUnit
        0,                            // auxUnitModifier
        0,                            // auxRateUnit
        0,                            // rel
        0,                            // auxOEMUnitHandle
        true,                         // isLinear
        PLDM_SENSOR_DATA_SIZE_SINT32, // sensorDataSize
        0,
        0,
        0,
        0, // resolution
        0,
        0,
        0,
        0, // offset
        0,
        0, // accuracy
        0, // plusTolerance
        0, // minusTolerance
        3,
        0,
        0,
        0, // hysteresis
        0, // supportedThresholds
        0, // thresholdAndHysteresisVolatility
        0,
        0,
        0x80,
        0x3f, // stateTransitionInterval=1.0
        0,
        0,
        0x80,
        0x3f, // updateInterval=1.0
        0xa0,
        0x86,
        0x01,
        0x00, // maxReadable = 100000
        0x60,
        0x79,
        0xfe,
        0xff,                           // minReadable = -10000
        PLDM_RANGE_FIELD_FORMAT_REAL32, // rangeFieldFormat
        0,                              // rangeFieldsupport
        0,
        0,
        0,
        0, // nominalValue = 0.0
        0x33,
        0x33,
        0x48,
        0x42, // normalMax = 50.05
        0x33,
        0x33,
        0x48,
        0xc2, // normalMin = -50.05
        0x83,
        0x00,
        0xc8,
        0x42, // warningHigh = 100.001
        0x83,
        0x00,
        0xc8,
        0xc2, // warningLow = -100.001
        0x83,
        0x00,
        0x48,
        0x43, // criticalHigh = 200.002
        0x83,
        0x00,
        0x48,
        0xc3, // criticalLow = -200.002
        0x62,
        0x00,
        0x96,
        0x43, // fatalHigh = 300.003
        0x62,
        0x00,
        0x96,
        0xc3 // fatalLow = -300.003
    };

    t1.pdrs.emplace_back(pdr1);
    auto rc = t1.parsePDRs();
    EXPECT_EQ(true, rc);
    EXPECT_EQ(1, t1.numericSensorPdrs.size());

    auto numericSensorPdrs = t1.numericSensorPdrs[0];
    EXPECT_EQ(1, numericSensorPdrs->sensor_id);
    EXPECT_EQ(PLDM_SENSOR_DATA_SIZE_SINT32,
              numericSensorPdrs->sensor_data_size);
    EXPECT_EQ(PLDM_ENTITY_POWER_SUPPLY, numericSensorPdrs->entity_type);
    EXPECT_EQ(2, numericSensorPdrs->base_unit);
    EXPECT_EQ(0.0, numericSensorPdrs->offset);
    EXPECT_EQ(3, numericSensorPdrs->hysteresis.value_s32);
    EXPECT_EQ(1.0, numericSensorPdrs->update_interval);
    EXPECT_EQ(100000, numericSensorPdrs->max_readable.value_s32);
    EXPECT_EQ(-100000, numericSensorPdrs->min_readable.value_s32);
    EXPECT_EQ(PLDM_RANGE_FIELD_FORMAT_REAL32,
              numericSensorPdrs->range_field_format);
    EXPECT_FLOAT_EQ(0, numericSensorPdrs->range_field_support.byte);
    EXPECT_FLOAT_EQ(0, numericSensorPdrs->nominal_value.value_f32);
    EXPECT_FLOAT_EQ(50.05f, numericSensorPdrs->normal_max.value_f32);
    EXPECT_FLOAT_EQ(-50.05f, numericSensorPdrs->normal_min.value_f32);
    EXPECT_FLOAT_EQ(100.001f, numericSensorPdrs->warning_high.value_f32);
    EXPECT_FLOAT_EQ(-100.001f, numericSensorPdrs->warning_low.value_f32);
    EXPECT_FLOAT_EQ(200.002f, numericSensorPdrs->critical_high.value_f32);
    EXPECT_FLOAT_EQ(-200.002f, numericSensorPdrs->critical_low.value_f32);
    EXPECT_FLOAT_EQ(300.003f, numericSensorPdrs->fatal_high.value_f32);
    EXPECT_FLOAT_EQ(-300.003f, numericSensorPdrs->fatal_low.value_f32);
}

TEST_F(TerminusTest, parseNumericSensorPDRInvalidSizeTest)
{
    std::string uuid1("00000000-0000-0000-0000-000000000001");
    auto t1 = Terminus(1, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid1,
                       terminusManager);
    // A corrupted PDR. The data after plusTolerance missed.
    std::vector<uint8_t> pdr1{
        0x0,
        0x0,
        0x0,
        0x1,                         // record handle
        0x1,                         // PDRHeaderVersion
        PLDM_NUMERIC_SENSOR_PDR,     // PDRType
        0x0,
        0x0,                         // recordChangeNumber
        34,
        0,                           // dataLength
        0,
        0,                           // PLDMTerminusHandle
        0x1,
        0x0,                         // sensorID=1
        PLDM_ENTITY_POWER_SUPPLY,
        0,                           // entityType=Power Supply(120)
        1,
        0,                           // entityInstanceNumber
        0x1,
        0x0,                         // containerID=1
        PLDM_NO_INIT,                // sensorInit
        false,                       // sensorAuxiliaryNamesPDR
        2,                           // baseUnit(2)=degrees C
        0,                           // unitModifier
        0,                           // rateUnit
        0,                           // baseOEMUnitHandle
        0,                           // auxUnit
        0,                           // auxUnitModifier
        0,                           // auxRateUnit
        0,                           // rel
        0,                           // auxOEMUnitHandle
        true,                        // isLinear
        PLDM_SENSOR_DATA_SIZE_UINT8, // sensorDataSize
        0,
        0,
        0,
        0, // resolution
        0,
        0,
        0,
        0, // offset
        0,
        0, // accuracy
        0  // plusTolerance
    };

    t1.pdrs.emplace_back(pdr1);
    auto rc = t1.parsePDRs();
    EXPECT_EQ(true, rc);
    EXPECT_EQ(0, t1.numericSensorPdrs.size());
}

TEST_F(TerminusTest, platformManagerInitTerminusCoverage)
{
    pldm::UUID uuid{"f72d6f90-5675-11ed-9b6a-0242ac120002"};
    pldm::MctpInfos mctpInfos{pldm::MctpInfo(
        12, uuid, "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe", 1,
        std::nullopt, "xyz.openbmc_project.MCTP.Endpoint.BindingTypes.PCIe",
        std::nullopt)};

    setupResponsesForDiscoverTerminus();
    terminusManager.discoverMctpTerminus(mctpInfos);
    ASSERT_EQ(termini.size(), 1u);

    auto terminus = terminusManager.getTerminus(uuid);
    ASSERT_NE(terminus, nullptr);

    setupResponsesForInitTerminus();
    auto rc = syncWaitWithDbusIo(platformManager.initTerminus());
    ASSERT_TRUE(rc.has_value());
    EXPECT_EQ(std::get<0>(*rc), PLDM_SUCCESS);
    EXPECT_EQ(terminus->numericSensorPdrs.size(), 1u);
}

TEST(PlatformMcErrors, invalidArgumentCoverage)
{
    ::errors::InvalidArgument ex{"TelemetryEndpoint"};
    EXPECT_STREQ(ex.name(), "xyz.openbmc_project.Common.Error.InvalidArgument");
    EXPECT_STREQ(ex.description(), "Out of range");
    EXPECT_EQ(ex.propertyName, "TelemetryEndpoint");
    EXPECT_FALSE(std::string(ex.what()).empty());
    EXPECT_GT(ex.get_errno(), 0);

    ::errors::InvalidArgument exWithInfo{"TelemetryEndpoint",
                                         "must be non-empty"};
    EXPECT_EQ(exWithInfo.propertyName, "TelemetryEndpoint");
    EXPECT_NE(std::string(exWithInfo.what()).find("must be non-empty"),
              std::string::npos);
}

TEST_F(TerminusTest, parseAdditionalPdrCoverage)
{
    std::string uuid("00000000-0000-0000-0000-0000000000AA");
    Terminus terminus(0x0A, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("TerminusA");

    auto effecterAuxPdr =
        makeAuxNamePdr(0x88, PLDM_EFFECTER_AUXILIARY_NAMES_PDR);
    auto numericEffecterPdr = makeNumericEffecterPdr(0x88, true);
    auto entityAssociationPdr = makeEntityAssociationPdr();
    auto oemPdr = makeOemPdr();
    std::vector<uint8_t> unknownPdr(sizeof(pldm_pdr_hdr), 0);
    auto* unknownHdr = reinterpret_cast<pldm_pdr_hdr*>(unknownPdr.data());
    unknownHdr->version = 1;
    unknownHdr->type = 0xFF;

    terminus.pdrs.emplace_back(effecterAuxPdr);
    terminus.pdrs.emplace_back(numericEffecterPdr);
    terminus.pdrs.emplace_back(entityAssociationPdr);
    terminus.pdrs.emplace_back(oemPdr);
    terminus.pdrs.emplace_back(unknownPdr);

    auto rc = terminus.parsePDRs();
    EXPECT_FALSE(rc);
    ASSERT_EQ(1u, terminus.numericEffecters.size());
    EXPECT_NE(nullptr, terminus.getEffecterAuxiliaryNames(0x88));
    ASSERT_EQ(1u, terminus.oemPdrs.size());
    EXPECT_EQ(0x1234u, std::get<0>(terminus.oemPdrs[0]));
    EXPECT_EQ(1u, std::get<1>(terminus.oemPdrs[0]));
    EXPECT_EQ(4u, std::get<2>(terminus.oemPdrs[0]).size());
    EXPECT_NE(std::string::npos,
              terminus.numericEffecters[0]->path.find("TerminusA_A"));
}

TEST_F(TerminusTest, repeatedParseAndStateSetPointerCoverage)
{
    std::string uuid("00000000-0000-0000-0000-0000000000A1");
    Terminus terminus(0x1A, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    auto invalidSensorAuxPdr = makeInvalidSensorAuxNamePdr(0x91);
    auto invalidEffecterAuxPdr = makeInvalidEffecterAuxNamePdr(0x92);
    terminus.pdrs.emplace_back(invalidSensorAuxPdr);
    terminus.pdrs.emplace_back(invalidEffecterAuxPdr);
    terminus.pdrs.emplace_back(makeNumericEffecterPdrVariant(
        0x93, PLDM_EFFECTER_DATA_SIZE_UINT16, PLDM_RANGE_FIELD_FORMAT_UINT16));

    EXPECT_TRUE(terminus.parsePDRs());
    ASSERT_NE(nullptr, terminus.interfaceAddedMatch);
    auto* match = terminus.interfaceAddedMatch.get();
    EXPECT_TRUE(terminus.parsePDRs());
    EXPECT_EQ(match, terminus.interfaceAddedMatch.get());

    const std::array<unsigned char, 7> stateInfoData{
        static_cast<unsigned char>(PLDM_STATESET_ID_HEALTHSTATE & 0xFF),
        static_cast<unsigned char>((PLDM_STATESET_ID_HEALTHSTATE >> 8) & 0xFF),
        0x2,
        0x01,
        0x80,
        static_cast<unsigned char>(PLDM_STATESET_ID_LINKSTATE),
        0x00};
    std::vector<StateSetData> stateSets;
    terminus.parseStateSetInfo(stateInfoData.data(), 1,
                               stateInfoData.data() + stateInfoData.size(),
                               stateSets);
    ASSERT_EQ(1u, stateSets.size());

    const std::array<unsigned char, 8> multiStateInfoData{
        static_cast<unsigned char>(PLDM_STATESET_ID_HEALTHSTATE & 0xFF),
        static_cast<unsigned char>((PLDM_STATESET_ID_HEALTHSTATE >> 8) & 0xFF),
        0x1,
        0x03,
        static_cast<unsigned char>(PLDM_STATESET_ID_LINKSTATE),
        static_cast<unsigned char>((PLDM_STATESET_ID_LINKSTATE >> 8) & 0xFF),
        0x1,
        0x03};
    stateSets.clear();
    terminus.parseStateSetInfo(
        multiStateInfoData.data(), 2,
        multiStateInfoData.data() + multiStateInfoData.size(), stateSets);
    ASSERT_EQ(2u, stateSets.size());
    EXPECT_EQ(2u, std::get<1>(stateSets[0]).size());
    EXPECT_EQ(2u, std::get<1>(stateSets[1]).size());
}

TEST_F(TerminusTest, parsePdrsEmptyCollectionsCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000174");
    Terminus terminus(0x74, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    EXPECT_TRUE(terminus.parsePDRs());
    EXPECT_TRUE(terminus.numericSensorPdrs.empty());
    EXPECT_TRUE(terminus.oemEnergyCountNumericSensorPdrs.empty());
    EXPECT_TRUE(terminus.numericEffecterPdrs.empty());
    EXPECT_TRUE(terminus.stateSensorPdrs.empty());
    EXPECT_TRUE(terminus.stateEffecterPdrs.empty());
    ASSERT_NE(nullptr, terminus.interfaceAddedMatch);

    auto* match = terminus.interfaceAddedMatch.get();
    EXPECT_TRUE(terminus.parsePDRs());
    EXPECT_EQ(match, terminus.interfaceAddedMatch.get());
}

TEST_F(TerminusTest, interfaceAddedAndOnlineOfflineCoverage)
{
    std::string uuid("00000000-0000-0000-0000-0000000000BB");
    Terminus terminus(0x0B, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    // Cover interfaceAdded fast path and refresh trigger path.
    pldm::dbus::PropertyMap properties;
    pldm::dbus::InterfaceMap interfaces;
    interfaces.emplace(std::string(overallSystemInterface), properties);
    auto rawBus = sdbusplus::bus::new_default();
    auto msg = rawBus.new_method_call("org.test",
                                      "/xyz/openbmc_project/inventory/test",
                                      "org.test.Interface", "Method");
    msg.append(sdbusplus::object_path("/xyz/openbmc_project/inventory/test"),
               interfaces);
    sealAndRewind(msg);
    EXPECT_NO_THROW(terminus.interfaceAdded(msg));

    terminus.initialized = true;
    EXPECT_GE(sd_bus_message_rewind(msg.get(), true), 0);
    EXPECT_NO_THROW(terminus.interfaceAdded(msg));

    auto numericSensorPdr = std::make_shared<pldm_numeric_sensor_value_pdr>();
    numericSensorPdr->sensor_id = 0x31;
    numericSensorPdr->entity_type = PLDM_ENTITY_SYS_BOARD;
    numericSensorPdr->entity_instance_num = 1;
    numericSensorPdr->container_id = 1;
    numericSensorPdr->base_unit = PLDM_SENSOR_UNIT_DEGRESS_C;
    numericSensorPdr->sensor_data_size = PLDM_SENSOR_DATA_SIZE_UINT8;
    numericSensorPdr->max_readable.value_u8 = 100;
    numericSensorPdr->min_readable.value_u8 = 0;
    numericSensorPdr->hysteresis.value_u8 = 1;
    numericSensorPdr->supported_thresholds.byte = 0;
    numericSensorPdr->range_field_support.byte = 0;
    numericSensorPdr->range_field_format = PLDM_RANGE_FIELD_FORMAT_UINT8;
    numericSensorPdr->resolution = 1.0f;
    numericSensorPdr->offset = 0.0f;
    numericSensorPdr->update_interval = 1.0f;

    auto numericEffecterPdr =
        std::make_shared<pldm_numeric_effecter_value_pdr>();
    numericEffecterPdr->effecter_id = 0x41;
    numericEffecterPdr->entity_type = PLDM_ENTITY_SYS_BOARD;
    numericEffecterPdr->entity_instance = 1;
    numericEffecterPdr->container_id = 1;
    numericEffecterPdr->base_unit = PLDM_SENSOR_UNIT_NONE;
    numericEffecterPdr->effecter_data_size = PLDM_EFFECTER_DATA_SIZE_UINT8;
    numericEffecterPdr->max_settable.value_u8 = 100;
    numericEffecterPdr->min_settable.value_u8 = 0;
    numericEffecterPdr->range_field_format = PLDM_RANGE_FIELD_FORMAT_UINT8;
    numericEffecterPdr->range_field_support.byte = 0x1F;
    numericEffecterPdr->nominal_value.value_u8 = 50;
    numericEffecterPdr->normal_max.value_u8 = 60;
    numericEffecterPdr->normal_min.value_u8 = 40;
    numericEffecterPdr->rated_max.value_u8 = 70;
    numericEffecterPdr->rated_min.value_u8 = 30;

    std::string sensorName{"offline_sensor"};
    std::string effecterName{"offline_effecter"};
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis0"};

    auto numericSensor = std::make_shared<NumericSensor>(
        terminus.getTid(), false, numericSensorPdr, sensorName, associationPath,
        nullptr);
    auto numericEffecter = std::make_shared<NumericEffecter>(
        terminus.getTid(), false, numericEffecterPdr, effecterName,
        associationPath, terminusManager);
    numericEffecter->needsUpdate = false;

    StateSetData healthStateData =
        std::make_tuple(static_cast<uint16_t>(PLDM_STATESET_ID_HEALTHSTATE),
                        PossibleStates{PLDM_STATESET_HEALTH_STATE_NORMAL,
                                       PLDM_STATESET_HEALTH_STATE_CRITICAL});
    StateSetInfo stateSensorInfo =
        std::make_tuple(EntityInfo{1, PLDM_ENTITY_SYS_BOARD, 1},
                        std::vector<StateSetData>{healthStateData});

    StateSetData bootRequestData =
        std::make_tuple(static_cast<uint16_t>(PLDM_STATESET_ID_BOOT_REQUEST),
                        PossibleStates{PLDM_STATESET_BOOT_REQUEST_NORMAL,
                                       PLDM_STATESET_BOOT_REQUEST_REQUESTED});
    StateSetInfo stateEffecterInfo =
        std::make_tuple(EntityInfo{1, PLDM_ENTITY_SYS_BOARD, 1},
                        std::vector<StateSetData>{bootRequestData});

    auto stateSensor = std::make_shared<StateSensor>(
        terminus.getTid(), false, 0x32, stateSensorInfo, nullptr,
        associationPath, nullptr);
    auto stateEffecter = std::make_shared<StateEffecter>(
        terminus.getTid(), false, 0x42, stateEffecterInfo, nullptr,
        associationPath, terminusManager);

    terminus.numericSensors.emplace_back(numericSensor);
    terminus.numericEffecters.emplace_back(numericEffecter);
    terminus.stateSensors.emplace_back(stateSensor);
    terminus.stateEffecters.emplace_back(stateEffecter);

    terminus.setOffline();
    EXPECT_FALSE(terminus.resumed);
    EXPECT_TRUE(std::isnan(numericSensor->getReading()));

    terminus.setOnline();
    EXPECT_TRUE(numericEffecter->needsUpdate);

    waitForRefreshAssociationsTask(terminus);
}

TEST_F(TerminusTest, setOfflineClearsThresholdAlarms)
{
    std::string uuid("00000000-0000-0000-0000-0000000000C9");
    Terminus terminus(0xC9, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    auto pdr = std::make_shared<pldm_numeric_sensor_value_pdr>();
    pdr->sensor_id = 0x35;
    pdr->entity_type = PLDM_ENTITY_SYS_BOARD;
    pdr->entity_instance_num = 1;
    pdr->container_id = 1;
    pdr->base_unit = PLDM_SENSOR_UNIT_DEGRESS_C;
    pdr->sensor_data_size = PLDM_SENSOR_DATA_SIZE_UINT8;
    pdr->max_readable.value_u8 = 150;
    pdr->min_readable.value_u8 = 0;
    pdr->hysteresis.value_u8 = 2;
    pdr->supported_thresholds.bits.bit0 = 1; // warning high
    pdr->supported_thresholds.bits.bit1 = 1; // critical high
    pdr->supported_thresholds.bits.bit2 = 1; // fatal high
    pdr->range_field_support.bits.bit3 = 1;  // warning high
    pdr->range_field_support.bits.bit4 = 1;  // critical high
    pdr->range_field_support.bits.bit5 = 1;  // fatal high
    pdr->range_field_format = PLDM_RANGE_FIELD_FORMAT_UINT8;
    pdr->warning_high.value_u8 = 80;
    pdr->critical_high.value_u8 = 90;
    pdr->fatal_high.value_u8 = 100;
    pdr->resolution = 1.0f;
    pdr->offset = 0.0f;
    pdr->update_interval = 1.0f;

    std::string sensorName{"offline_alarm_sensor"};
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis0"};
    auto sensor = std::make_shared<NumericSensor>(
        terminus.getTid(), false, pdr, sensorName, associationPath, nullptr);
    ASSERT_NE(sensor->thresholdWarningIntf, nullptr);
    ASSERT_NE(sensor->thresholdCriticalIntf, nullptr);
    ASSERT_NE(sensor->thresholdFatalIntf, nullptr);
    terminus.numericSensors.emplace_back(sensor);

    // Overheat: every high alarm asserts
    sensor->updateReading(true, true, 120);
    ASSERT_TRUE(sensor->thresholdWarningIntf->warningAlarmHigh());
    ASSERT_TRUE(sensor->thresholdCriticalIntf->criticalAlarmHigh());
    ASSERT_TRUE(sensor->thresholdFatalIntf->hardShutdownAlarmHigh());

    // Terminus goes offline (e.g. run power off): no reading and no stale
    // alarm that could hold the system off at the next power on
    terminus.setOffline();
    EXPECT_TRUE(std::isnan(sensor->getReading()));
    EXPECT_FALSE(sensor->thresholdWarningIntf->warningAlarmHigh());
    EXPECT_FALSE(sensor->thresholdCriticalIntf->criticalAlarmHigh());
    EXPECT_FALSE(sensor->thresholdFatalIntf->hardShutdownAlarmHigh());

    // Back online: alarms stay clear until a valid reading arrives
    terminus.setOnline();
    EXPECT_FALSE(sensor->thresholdFatalIntf->hardShutdownAlarmHigh());

    // Device still hot: the first valid reading re-asserts the alarms
    sensor->updateReading(true, true, 120);
    EXPECT_TRUE(sensor->thresholdWarningIntf->warningAlarmHigh());
    EXPECT_TRUE(sensor->thresholdCriticalIntf->criticalAlarmHigh());
    EXPECT_TRUE(sensor->thresholdFatalIntf->hardShutdownAlarmHigh());

    // Same with an MCTP EID mapped for the terminus (logged on clear)
    const pldm::MctpInfo mctpInfo(0x4A, uuid, "usb", 1, std::nullopt,
                                  "mctp-over-usb", std::nullopt);
    ASSERT_EQ(terminusManager.mapTid(mctpInfo, terminus.getTid()),
              terminus.getTid());
    terminus.setOffline();
    EXPECT_FALSE(sensor->thresholdWarningIntf->warningAlarmHigh());
    EXPECT_FALSE(sensor->thresholdCriticalIntf->criticalAlarmHigh());
    EXPECT_FALSE(sensor->thresholdFatalIntf->hardShutdownAlarmHigh());

    // Device cooled down instead: alarms stay clear
    terminus.setOnline();
    sensor->updateReading(true, true, 50);
    EXPECT_FALSE(sensor->thresholdWarningIntf->warningAlarmHigh());
    EXPECT_FALSE(sensor->thresholdCriticalIntf->criticalAlarmHigh());
    EXPECT_FALSE(sensor->thresholdFatalIntf->hardShutdownAlarmHigh());
}

TEST_F(TerminusTest, setOfflineThenOnlineUpdatesSensorAvailability)
{
    std::string uuid("00000000-0000-0000-0000-0000000000CA");
    Terminus terminus(0xCA, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    std::string sensorName{"offline_online_sensor"};
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis0"};
    const std::shared_ptr<NumericSensor> numericSensor =
        std::make_shared<NumericSensor>(terminus.getTid(), false,
                                        makeNumericSensorValuePdrStruct(0x36),
                                        sensorName, associationPath, nullptr);
    const std::shared_ptr<StateSensor> stateSensor =
        std::make_shared<StateSensor>(terminus.getTid(), false, 0x37,
                                      makeSimpleStateSetInfo(), nullptr,
                                      associationPath, nullptr);
    terminus.numericSensors.emplace_back(numericSensor);
    terminus.stateSensors.emplace_back(stateSensor);

    numericSensor->updateReading(true, true, 42);
    EXPECT_TRUE(numericSensor->isAvailable());
    EXPECT_TRUE(numericSensor->isFunctional());
    EXPECT_TRUE(stateSensor->isAvailable());
    EXPECT_TRUE(stateSensor->isFunctional());

    terminus.setOffline();
    EXPECT_FALSE(numericSensor->isAvailable());
    EXPECT_FALSE(numericSensor->isFunctional());
    EXPECT_TRUE(std::isnan(numericSensor->getReading()));
    EXPECT_FALSE(stateSensor->isAvailable());
    EXPECT_FALSE(stateSensor->isFunctional());

    // Back online: available again, but functional only after the next
    // successful read
    terminus.setOnline();
    EXPECT_TRUE(numericSensor->isAvailable());
    EXPECT_FALSE(numericSensor->isFunctional());
    EXPECT_TRUE(std::isnan(numericSensor->getReading()));
    EXPECT_TRUE(stateSensor->isAvailable());
    EXPECT_FALSE(stateSensor->isFunctional());
}

TEST_F(TerminusTest, nvidiaEnergyCountOemPdrCoverage)
{
    constexpr uint16_t sensorId = 0x91;
    std::string uuid("00000000-0000-0000-0000-0000000000EE");
    Terminus terminus(0x0E, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    auto oemEnergyPdr = makeNvidiaEnergyCountOemPdr(sensorId);
    terminus.pdrs.emplace_back(oemEnergyPdr);

    ASSERT_TRUE(terminus.parsePDRs());
    ASSERT_EQ(1u, terminus.numericSensors.size());

    auto sensor = terminus.numericSensors[0];
    EXPECT_EQ(static_cast<uint8_t>(POLLING_METHOD_INDICATOR_PLDM_TYPE_OEM),
              sensor->getPollingIndicator());
    sensor->updateReading(true, true, 42);
    EXPECT_TRUE(std::isfinite(sensor->getReading()));
}

// Truncate an energy-count OEM PDR so vendor data keeps only keepBytes.
static std::vector<uint8_t> makeTruncatedEnergyCountOemPdr(uint16_t sensorId,
                                                           size_t keepBytes)
{
    auto pdr = makeNvidiaEnergyCountOemPdr(sensorId);
    pdr.resize(offsetof(pldm_oem_pdr, vendor_specific_data) + keepBytes);
    auto* oem = reinterpret_cast<pldm_oem_pdr*>(pdr.data());
    oem->hdr.length = pdr.size() - sizeof(pldm_pdr_hdr);
    oem->data_length = keepBytes - 1;
    return pdr;
}

// Energy-count OEM PDRs the parser rejects: one shorter than the minimum
// record size (0x92), and one long enough for the minimum but one byte short
// of its declared UINT16 max/min readable fields (0x93).
static std::vector<std::vector<uint8_t>> makeMalformedEnergyCountOemPdrs()
{
    return {makeTruncatedEnergyCountOemPdr(
                0x92,
                PLDM_PDR_OEM_ENERGYCOUNT_NUMERIC_SENSOR_PDR_MIN_LENGTH - 1),
            makeTruncatedEnergyCountOemPdr(
                0x93, PLDM_PDR_OEM_ENERGYCOUNT_NUMERIC_SENSOR_PDR_FIXED_LENGTH +
                          2 * sizeof(uint16_t) - 1)};
}

TEST_F(TerminusTest, malformedEnergyCountOemPdrIsNotCachedOnDiscovery)
{
    std::string uuid("00000000-0000-0000-0000-0000000000ED");
    Terminus terminus(0x0D, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    terminus.pdrs = makeMalformedEnergyCountOemPdrs();
    terminus.pdrs.emplace_back(makeNvidiaEnergyCountOemPdr(0x94));
    ASSERT_TRUE(terminus.parsePDRs());

    EXPECT_EQ(3u, terminus.pdrs.size());
    ASSERT_EQ(1u, terminus.oemEnergyCountNumericSensorPdrs.size());
    EXPECT_NE(nullptr, terminus.oemEnergyCountNumericSensorPdrs[0]);
    ASSERT_EQ(1u, terminus.numericSensors.size());
    EXPECT_EQ(0x94, terminus.numericSensors[0]->sensorId);
}

TEST_F(TerminusTest, malformedEnergyCountOemPdrIsNotCachedOnRefresh)
{
    std::string uuid("00000000-0000-0000-0000-0000000000EC");
    Terminus terminus(0x0C, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    // Incremental refresh keeps the raw records but creates a sensor only for
    // the valid one.
    auto newPdrs = makeMalformedEnergyCountOemPdrs();
    newPdrs.emplace_back(makeNvidiaEnergyCountOemPdr(0x94));
    terminus.addNewPdrs(newPdrs);

    EXPECT_EQ(3u, terminus.pdrs.size());
    ASSERT_EQ(1u, terminus.oemEnergyCountNumericSensorPdrs.size());
    EXPECT_NE(nullptr, terminus.oemEnergyCountNumericSensorPdrs[0]);
    ASSERT_EQ(1u, terminus.numericSensors.size());
    EXPECT_EQ(0x94, terminus.numericSensors[0]->sensorId);
}

TEST_F(TerminusTest, parseNumericEffecterPdrCoverageMatrix)
{
    std::string uuid("00000000-0000-0000-0000-0000000000EF");
    Terminus terminus(0x0F, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("TerminusEffecter");

    struct NumericEffecterCase
    {
        uint8_t effecterDataSize;
        uint8_t rangeFieldFormat;
    };
    /* UINT64/SINT64 effecter sizes (enum values 10/11) are rejected by
     * decode_numeric_effecter_pdr_data() in libpldm 0.14.0 because it
     * guards with PLDM_SENSOR_DATA_SIZE_MAX (=7) instead of
     * PLDM_EFFECTER_DATA_SIZE_MAX (=11).  Omit them until that upstream
     * libpldm bug is fixed and the CI Docker image is rebuilt. */
    const std::array<NumericEffecterCase, 7> cases{{
        {PLDM_EFFECTER_DATA_SIZE_UINT8, PLDM_RANGE_FIELD_FORMAT_UINT8},
        {PLDM_EFFECTER_DATA_SIZE_SINT8, PLDM_RANGE_FIELD_FORMAT_SINT8},
        {PLDM_EFFECTER_DATA_SIZE_UINT16, PLDM_RANGE_FIELD_FORMAT_UINT16},
        {PLDM_EFFECTER_DATA_SIZE_SINT16, PLDM_RANGE_FIELD_FORMAT_SINT16},
        {PLDM_EFFECTER_DATA_SIZE_UINT32, PLDM_RANGE_FIELD_FORMAT_UINT32},
        {PLDM_EFFECTER_DATA_SIZE_SINT32, PLDM_RANGE_FIELD_FORMAT_SINT32},
        {PLDM_EFFECTER_DATA_SIZE_UINT32, PLDM_RANGE_FIELD_FORMAT_REAL32},
    }};

    uint16_t effecterId = 0xA0;
    for (const auto& item : cases)
    {
        terminus.pdrs.emplace_back(makeNumericEffecterPdrVariant(
            effecterId++, item.effecterDataSize, item.rangeFieldFormat));
    }

    terminus.pdrs.emplace_back(
        makeNumericEffecterPdrVariant(effecterId++, 0xFF, 0xFF));

    EXPECT_TRUE(terminus.parsePDRs());
    /* The last PDR (effecterDataSize=0xFF) is invalid and rejected by
     * decode_numeric_effecter_pdr_data(), so only the 7 valid PDRs
     * are stored. */
    EXPECT_EQ(cases.size(), terminus.numericEffecterPdrs.size());
    EXPECT_EQ(cases.size(), terminus.numericEffecters.size());
    EXPECT_NE(std::string::npos,
              terminus.numericEffecters.front()->path.find("TerminusEffecter"));
}

TEST_F(TerminusTest, parseNumericEffecterPdrUint16RangeCoverage)
{
    std::string uuid("00000000-0000-0000-0000-0000000000F1");
    Terminus terminus(0x11, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    auto pdr = makeNumericEffecterPdrVariant(
        0xB1, PLDM_EFFECTER_DATA_SIZE_UINT16, PLDM_RANGE_FIELD_FORMAT_UINT16);
    auto parsedPdr = terminus.parseNumericEffecterPDR(pdr);

    ASSERT_NE(nullptr, parsedPdr);
    EXPECT_EQ(PLDM_RANGE_FIELD_FORMAT_UINT16, parsedPdr->range_field_format);
    EXPECT_EQ(500u, parsedPdr->nominal_value.value_u16);
    EXPECT_EQ(700u, parsedPdr->rated_max.value_u16);
}

TEST_F(TerminusTest, parseNumericEffecterPdrSInt16RangeCoverage)
{
    std::string uuid("00000000-0000-0000-0000-0000000000F2");
    Terminus terminus(0x12, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    auto pdr = makeNumericEffecterPdrVariant(
        0xB2, PLDM_EFFECTER_DATA_SIZE_SINT16, PLDM_RANGE_FIELD_FORMAT_SINT16);
    auto parsedPdr = terminus.parseNumericEffecterPDR(pdr);

    ASSERT_NE(nullptr, parsedPdr);
    EXPECT_EQ(PLDM_RANGE_FIELD_FORMAT_SINT16, parsedPdr->range_field_format);
    EXPECT_EQ(100, parsedPdr->nominal_value.value_s16);
    EXPECT_EQ(-300, parsedPdr->rated_min.value_s16);
}

TEST_F(TerminusTest, parseNumericEffecterPdrUint32RangeCoverage)
{
    std::string uuid("00000000-0000-0000-0000-0000000000F3");
    Terminus terminus(0x13, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    auto pdr = makeNumericEffecterPdrVariant(
        0xB3, PLDM_EFFECTER_DATA_SIZE_UINT32, PLDM_RANGE_FIELD_FORMAT_UINT32);
    auto parsedPdr = terminus.parseNumericEffecterPDR(pdr);

    ASSERT_NE(nullptr, parsedPdr);
    EXPECT_EQ(PLDM_RANGE_FIELD_FORMAT_UINT32, parsedPdr->range_field_format);
    EXPECT_EQ(50000u, parsedPdr->nominal_value.value_u32);
    EXPECT_EQ(30000u, parsedPdr->rated_min.value_u32);
}

TEST_F(TerminusTest, parseNumericEffecterPdrSInt32RangeCoverage)
{
    std::string uuid("00000000-0000-0000-0000-0000000000F4");
    Terminus terminus(0x14, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    auto pdr = makeNumericEffecterPdrVariant(
        0xB4, PLDM_EFFECTER_DATA_SIZE_SINT32, PLDM_RANGE_FIELD_FORMAT_SINT32);
    auto parsedPdr = terminus.parseNumericEffecterPDR(pdr);

    ASSERT_NE(nullptr, parsedPdr);
    EXPECT_EQ(PLDM_RANGE_FIELD_FORMAT_SINT32, parsedPdr->range_field_format);
    EXPECT_EQ(10000, parsedPdr->nominal_value.value_s32);
    EXPECT_EQ(-30000, parsedPdr->rated_min.value_s32);
}

TEST_F(TerminusTest, parseNumericEffecterPdrReal32RangeCoverage)
{
    std::string uuid("00000000-0000-0000-0000-0000000000F5");
    Terminus terminus(0x15, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    auto pdr = makeNumericEffecterPdrVariant(
        0xB5, PLDM_EFFECTER_DATA_SIZE_UINT32, PLDM_RANGE_FIELD_FORMAT_REAL32);
    auto parsedPdr = terminus.parseNumericEffecterPDR(pdr);

    ASSERT_NE(nullptr, parsedPdr);
    EXPECT_EQ(PLDM_RANGE_FIELD_FORMAT_REAL32, parsedPdr->range_field_format);
    EXPECT_FLOAT_EQ(12.5f, parsedPdr->nominal_value.value_f32);
    EXPECT_FLOAT_EQ(-30.5f, parsedPdr->rated_min.value_f32);
}

TEST_F(TerminusTest, parseSensorAuxiliaryNamesMultipleStringsCoverage)
{
    std::string uuid("00000000-0000-0000-0000-0000000000F6");
    Terminus terminus(0x16, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    auto sensorAuxNames =
        terminus.parseSensorAuxiliaryNamesPDR(makeMultiSensorAuxNamePdr(0x1B1));

    ASSERT_NE(nullptr, sensorAuxNames);
    const auto& [sensorId, sensorCount, names] = *sensorAuxNames;
    EXPECT_EQ(0x1B1, sensorId);
    EXPECT_EQ(2, sensorCount);
    ASSERT_EQ(2u, names.size());
    ASSERT_EQ(2u, names[0].size());
    EXPECT_EQ("en", names[0][0].first);
    EXPECT_EQ("CPU0", names[0][0].second);
    EXPECT_EQ("fr", names[0][1].first);
    EXPECT_EQ("UC0", names[0][1].second);
    ASSERT_EQ(1u, names[1].size());
    EXPECT_EQ("DIMM0", names[1][0].second);
}

TEST_F(TerminusTest, parseSensorAuxiliaryNamesShortHeaderReturnsNull)
{
    std::string uuid("00000000-0000-0000-0000-0000000001A0");
    Terminus terminus(0xA0, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    // Buffer smaller than the fixed PDR header must be rejected.
    std::vector<uint8_t> pdr(sizeof(pldm_pdr_hdr), 0);
    EXPECT_EQ(nullptr, terminus.parseSensorAuxiliaryNamesPDR(pdr));
}

TEST_F(TerminusTest,
       parseSensorAuxiliaryNamesUnterminatedLanguageTagReturnsNull)
{
    std::string uuid("00000000-0000-0000-0000-0000000001A1");
    Terminus terminus(0xA1, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    auto pdr = makeSensorAuxNameHeader(0x1C0, 1); // sensor_count = 1
    pdr.push_back(0x1);                           // nameStringCount = 1
    pdr.push_back('e');                           // language tag, no NUL
    pdr.push_back('n');
    updatePdrLength(pdr);
    EXPECT_EQ(nullptr, terminus.parseSensorAuxiliaryNamesPDR(pdr));
}

TEST_F(TerminusTest, parseSensorAuxiliaryNamesNameOffsetAtEndReturnsNull)
{
    std::string uuid("00000000-0000-0000-0000-0000000001A2");
    Terminus terminus(0xA2, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    auto pdr = makeSensorAuxNameHeader(0x1C1, 1); // sensor_count = 1
    pdr.push_back(0x1);                           // nameStringCount = 1
    appendCString(pdr, "en");                     // tag, then buffer ends
    updatePdrLength(pdr);
    // No room remains for the UTF-16 name string.
    EXPECT_EQ(nullptr, terminus.parseSensorAuxiliaryNamesPDR(pdr));
}

TEST_F(TerminusTest, parseSensorAuxiliaryNamesUnterminatedUtf16NameReturnsNull)
{
    std::string uuid("00000000-0000-0000-0000-0000000001A3");
    Terminus terminus(0xA3, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    auto pdr = makeSensorAuxNameHeader(0x1C2, 1);
    pdr.push_back(0x1);       // nameStringCount = 1
    appendCString(pdr, "en"); // valid language tag
    pdr.push_back(0x0);       // one UTF-16 code unit, no 0x0000 terminator
    pdr.push_back('X');
    updatePdrLength(pdr);
    EXPECT_EQ(nullptr, terminus.parseSensorAuxiliaryNamesPDR(pdr));
}

TEST_F(TerminusTest, parseEffecterAuxiliaryNamesShortHeaderReturnsNull)
{
    std::string uuid("00000000-0000-0000-0000-0000000001A4");
    Terminus terminus(0xA4, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::vector<uint8_t> pdr(sizeof(pldm_pdr_hdr), 0);
    EXPECT_EQ(nullptr, terminus.parseEffecterAuxiliaryNamesPDR(pdr));
}

TEST_F(TerminusTest,
       parseEffecterAuxiliaryNamesUnterminatedLanguageTagReturnsNull)
{
    std::string uuid("00000000-0000-0000-0000-0000000001A5");
    Terminus terminus(0xA5, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    auto pdr = makeEffecterAuxNameHeader(0x1C3, 1); // effecter_count = 1
    pdr.push_back(0x1);                             // nameStringCount = 1
    pdr.push_back('e');                             // language tag, no NUL
    pdr.push_back('n');
    updatePdrLength(pdr);
    EXPECT_EQ(nullptr, terminus.parseEffecterAuxiliaryNamesPDR(pdr));
}

TEST_F(TerminusTest, parseEffecterAuxiliaryNamesNameOffsetAtEndReturnsNull)
{
    std::string uuid("00000000-0000-0000-0000-0000000001A6");
    Terminus terminus(0xA6, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    auto pdr = makeEffecterAuxNameHeader(0x1C4, 1);
    pdr.push_back(0x1);
    appendCString(pdr, "en"); // tag, then buffer ends (no UTF-16 name)
    updatePdrLength(pdr);
    EXPECT_EQ(nullptr, terminus.parseEffecterAuxiliaryNamesPDR(pdr));
}

TEST_F(TerminusTest,
       parseEffecterAuxiliaryNamesUnterminatedUtf16NameReturnsNull)
{
    std::string uuid("00000000-0000-0000-0000-0000000001A7");
    Terminus terminus(0xA7, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    auto pdr = makeEffecterAuxNameHeader(0x1C5, 1);
    pdr.push_back(0x1);
    appendCString(pdr, "en");
    pdr.push_back(0x0); // one UTF-16 code unit, no 0x0000 terminator
    pdr.push_back('X');
    updatePdrLength(pdr);
    EXPECT_EQ(nullptr, terminus.parseEffecterAuxiliaryNamesPDR(pdr));
}

TEST_F(TerminusTest, parseSensorAuxiliaryNamesOversizedLanguageTagReturnsNull)
{
    std::string uuid("00000000-0000-0000-0000-0000000001A8");
    Terminus terminus(0xA8, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    auto pdr = makeSensorAuxNameHeader(0x1C6, 1);
    pdr.push_back(0x1); // nameStringCount = 1
    // Language tag longer than PLDM_STR_UTF_8_MAX_LEN, still NUL-terminated.
    appendCString(pdr, std::string(PLDM_STR_UTF_8_MAX_LEN + 1, 'a').c_str());
    appendUtf16BeCString(pdr, "en");
    updatePdrLength(pdr);
    EXPECT_EQ(nullptr, terminus.parseSensorAuxiliaryNamesPDR(pdr));
}

TEST_F(TerminusTest, parseSensorAuxiliaryNamesOversizedUtf16NameReturnsNull)
{
    std::string uuid("00000000-0000-0000-0000-0000000001A9");
    Terminus terminus(0xA9, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    auto pdr = makeSensorAuxNameHeader(0x1C7, 1);
    pdr.push_back(0x1); // nameStringCount = 1
    appendCString(pdr, "en");
    // UTF-16 name longer than PLDM_STR_UTF_16_MAX_LEN, still terminated.
    appendUtf16BeCString(pdr,
                         std::string(PLDM_STR_UTF_16_MAX_LEN + 1, 'a').c_str());
    updatePdrLength(pdr);
    EXPECT_EQ(nullptr, terminus.parseSensorAuxiliaryNamesPDR(pdr));
}

TEST_F(TerminusTest, parseEffecterAuxiliaryNamesMultipleStringsCoverage)
{
    std::string uuid("00000000-0000-0000-0000-0000000000F7");
    Terminus terminus(0x17, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    auto effecterAuxNames = terminus.parseEffecterAuxiliaryNamesPDR(
        makeMultiEffecterAuxNamePdr(0x2B1));

    ASSERT_NE(nullptr, effecterAuxNames);
    const auto& [effecterId, effecterCount, names] = *effecterAuxNames;
    EXPECT_EQ(0x2B1, effecterId);
    EXPECT_EQ(2, effecterCount);
    ASSERT_EQ(2u, names.size());
    ASSERT_EQ(2u, names[0].size());
    EXPECT_EQ("en", names[0][0].first);
    EXPECT_EQ("PowerCap", names[0][0].second);
    EXPECT_EQ("es", names[0][1].first);
    EXPECT_EQ("Potencia", names[0][1].second);
    ASSERT_EQ(1u, names[1].size());
    EXPECT_EQ("Throttle", names[1][0].second);
}

TEST_F(TerminusTest, parseOemPdrZeroLengthCoverage)
{
    std::string uuid("00000000-0000-0000-0000-0000000000F8");
    Terminus terminus(0x18, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    auto parsedPdr = terminus.parseOemPDR(makeZeroLengthOemPdr());

    EXPECT_EQ(0x4321u, std::get<0>(parsedPdr));
    EXPECT_EQ(2u, std::get<1>(parsedPdr));
    ASSERT_EQ(1u, std::get<2>(parsedPdr).size());
    EXPECT_EQ(0u, std::get<2>(parsedPdr)[0]);
}

TEST_F(TerminusTest, parseOemPdrPayloadCopyCoverage)
{
    std::string uuid("00000000-0000-0000-0000-0000000000F9");
    Terminus terminus(0x19, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    auto parsedPdr = terminus.parseOemPDR(makeOemPdr());

    EXPECT_EQ(0x1234u, std::get<0>(parsedPdr));
    EXPECT_EQ(1u, std::get<1>(parsedPdr));
    ASSERT_EQ(4u, std::get<2>(parsedPdr).size());
    EXPECT_EQ(0xAAu, std::get<2>(parsedPdr)[0]);
    EXPECT_EQ(0xBBu, std::get<2>(parsedPdr)[1]);
    EXPECT_EQ(0xCCu, std::get<2>(parsedPdr)[2]);
    EXPECT_EQ(0u, std::get<2>(parsedPdr)[3]);
}

TEST_F(TerminusTest, parseNumericSensorPdrInvalidCoverage)
{
    std::string uuid("00000000-0000-0000-0000-0000000000FA");
    Terminus terminus(0x1A, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    auto numericPdr = makeNumericSensorValuePdrStruct(0x1C1);
    numericPdr->hdr.version = 1;
    numericPdr->hdr.type = PLDM_NUMERIC_SENSOR_PDR;

    auto invalidPdrData = structToBytes(*numericPdr);
    invalidPdrData.resize(sizeof(pldm_value_pdr_hdr) + 1);
    updatePdrLength(invalidPdrData);

    EXPECT_EQ(nullptr, terminus.parseNumericSensorPDR(invalidPdrData));
}

TEST_F(TerminusTest, parsePDRsInvalidNumericSensorCoverage)
{
    std::string uuid("00000000-0000-0000-0000-0000000000FB");
    Terminus terminus(0x1B, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    auto numericPdr = makeNumericSensorValuePdrStruct(0x1C2);
    numericPdr->hdr.version = 1;
    numericPdr->hdr.type = PLDM_NUMERIC_SENSOR_PDR;

    auto invalidPdrData = structToBytes(*numericPdr);
    invalidPdrData.resize(sizeof(pldm_value_pdr_hdr) + 1);
    updatePdrLength(invalidPdrData);

    terminus.pdrs.emplace_back(std::move(invalidPdrData));

    EXPECT_TRUE(terminus.parsePDRs());
    EXPECT_TRUE(terminus.numericSensorPdrs.empty());
}

TEST_F(TerminusTest, addStateSensorAndEffecterCoverage)
{
    constexpr uint16_t sensorId = 0x211;
    constexpr uint16_t effecterId = 0x311;
    std::string uuid("00000000-0000-0000-0000-0000000000F0");
    Terminus terminus(0x10, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("TerminusState");

    auto sensorAuxPdr = makeSensorAuxNamePdr(sensorId);
    auto stateSensorPdr = makeStateSensorPdr(
        sensorId, PLDM_ENTITY_SYS_BOARD, PLDM_STATESET_ID_HEALTHSTATE, true);
    auto effecterAuxPdr =
        makeAuxNamePdr(effecterId, PLDM_EFFECTER_AUXILIARY_NAMES_PDR);
    auto stateEffecterPdr = makeStateEffecterPdr(
        effecterId, PLDM_ENTITY_SYS_BOARD, PLDM_STATESET_ID_BOOT_REQUEST);

    terminus.pdrs.emplace_back(sensorAuxPdr);
    terminus.pdrs.emplace_back(stateSensorPdr);
    terminus.pdrs.emplace_back(effecterAuxPdr);
    terminus.pdrs.emplace_back(stateEffecterPdr);

    ASSERT_TRUE(terminus.parsePDRs());
    ASSERT_EQ(1u, terminus.stateSensors.size());
    ASSERT_EQ(1u, terminus.stateEffecters.size());
}

TEST_F(TerminusTest, privateGetterAndUpdateAssociationsCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000156");
    Terminus terminus(0x56, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("TerminusPrivate");
    systemInventoryPath() =
        "/xyz/openbmc_project/inventory/system/chassis/chassis56";

    const std::string boardPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis56/board0"};
    inventoriesOf(terminus).emplace_back(boardPath, PLDM_ENTITY_SYS_BOARD, 1);
    inventoryParentsOf(terminus)[boardPath] = systemInventoryPath();
    EntityInfo containerEntity{PLDM_PLATFORM_ENTITY_SYSTEM_CONTAINER_ID,
                               PLDM_ENTITY_SYS_BOARD, 1};
    addAssociation(terminus, 1,
                   std::make_pair(containerEntity, std::set<EntityInfo>{}));

    pldm::platform_mc::AuxiliaryNames pdrAuxNames{{{"en", "AuxSensor"}}};
    terminus.sensorAuxiliaryNamesTbl.emplace_back(
        std::make_shared<SensorAuxiliaryNames>(0x52, 1, pdrAuxNames));

    pldm::platform_mc::AuxiliaryNames overwriteAuxNames{
        {{"en", "OverwriteSensor"}}};
    terminus.sensorAuxNameOverwriteTbl[0x53] = std::make_tuple(
        overwriteAuxNames,
        "/xyz/openbmc_project/inventory/system/chassis/chassis53");
    terminus.sensorAuxNameOverwriteTbl[0x54] = std::make_tuple(
        overwriteAuxNames, "/xyz/openbmc_project/not_inventory/chassis53");

#ifdef OEM_NVIDIA
    std::vector<pldm::dbus::PathAssociation> associations{
        {"chassis", "all_states", systemInventoryPath()}};
    terminus.sensorPortInfoOverwriteTbl[0x53] = std::make_tuple(
        PortType::UpstreamPort, std::string("PCIe"), 32000, associations);
    terminus.sensorEventInfoOverwriteTbl[0x53] =
        std::make_shared<pldm::utils::SensorEventInfo>(
            "CPU56", std::unordered_map<std::string, std::string>{
                         {"PLDM_SENSOR_UPPERCRITICAL", "EID56"}});
#endif

    auto overwriteNames = terminus.getSensorAuxiliaryNames(0x53);
    ASSERT_NE(nullptr, overwriteNames);
    EXPECT_TRUE(terminus.getInventoryPath(0x53).has_value());
    EXPECT_FALSE(terminus.getInventoryPath(0x54).has_value());

#ifdef OEM_NVIDIA
    EXPECT_NE(nullptr, terminus.getSensorPortInfo(0x53));
    EXPECT_EQ(nullptr, terminus.getSensorPortInfo(0xFF));
    EXPECT_NE(nullptr, terminus.getSensorEventInfo(0x53));
    EXPECT_EQ(nullptr, terminus.getSensorEventInfo(0xFF));
#endif

    std::string associationPath = systemInventoryPath();
    auto pdrNoAux = makeNumericSensorValuePdrStruct(0x51);
    auto pdrWithAux = makeNumericSensorValuePdrStruct(0x52);
    auto pdrOverwrite = makeNumericSensorValuePdrStruct(0x53);
    std::string noAuxName{"sensor_no_aux_56"};
    std::string auxName{"sensor_aux_56"};
    std::string overwriteName{"sensor_overwrite_56"};
    auto noAuxSensor =
        std::make_shared<NumericSensor>(terminus.getTid(), false, pdrNoAux,
                                        noAuxName, associationPath, nullptr);
    auto auxSensor =
        std::make_shared<NumericSensor>(terminus.getTid(), false, pdrWithAux,
                                        auxName, associationPath, nullptr);
    auto overwriteSensor = std::make_shared<NumericSensor>(
        terminus.getTid(), false, pdrOverwrite, overwriteName, associationPath,
        nullptr);
    terminus.numericSensors.emplace_back(noAuxSensor);
    terminus.numericSensors.emplace_back(auxSensor);
    terminus.numericSensors.emplace_back(overwriteSensor);

    auto effecterPdr = makeNumericEffecterValuePdrStruct(0x61);
    std::string effecterName{"effecter_56"};
    auto effecter = std::make_shared<NumericEffecter>(
        terminus.getTid(), false, effecterPdr, effecterName, associationPath,
        terminusManager);
    terminus.numericEffecters.emplace_back(effecter);

    auto stateInfo = makeSimpleStateSetInfo();
    auto stateSensor =
        std::make_shared<StateSensor>(terminus.getTid(), false, 0x62, stateInfo,
                                      nullptr, associationPath, nullptr);
    auto stateEffecter = std::make_shared<StateEffecter>(
        terminus.getTid(), false, 0x63, stateInfo, nullptr, associationPath,
        terminusManager);
    terminus.stateSensors.emplace_back(stateSensor);
    terminus.stateEffecters.emplace_back(stateEffecter);

    terminusManager.numericSensorsWithoutAuxName = false;
    auto updateRc = syncWaitWithDbusIo(terminus.updateAssociations());
    ASSERT_TRUE(updateRc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*updateRc));

    EXPECT_EQ(nullptr, noAuxSensor->valueIntf);
    EXPECT_NE(std::string::npos, auxSensor->path.find("TerminusPrivate_"));
    EXPECT_NE(std::string::npos, overwriteSensor->path.find("OverwriteSensor"));
}

TEST_F(TerminusTest, auxiliaryAndEffecterGetterMatrixCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000190");
    Terminus terminus(0x90, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    pldm::platform_mc::AuxiliaryNames sensorNames{{{"en", "SensorAux"}}};
    auto sensorAuxiliaryNames =
        std::make_shared<SensorAuxiliaryNames>(0x91, 1, sensorNames);
    terminus.sensorAuxiliaryNamesTbl.emplace_back(sensorAuxiliaryNames);

    pldm::platform_mc::AuxiliaryNames effecterNames{{{"en", "EffecterAux"}}};
    auto effecterAuxiliaryNames =
        std::make_shared<EffecterAuxiliaryNames>(0x92, 1, effecterNames);
    terminus.effecterAuxiliaryNamesTbl.emplace_back(effecterAuxiliaryNames);

    EXPECT_EQ(sensorAuxiliaryNames, terminus.getSensorAuxiliaryNames(0x91));
    EXPECT_EQ(nullptr, terminus.getSensorAuxiliaryNames(0x93));
    EXPECT_EQ(effecterAuxiliaryNames, terminus.getEffecterAuxiliaryNames(0x92));
    EXPECT_EQ(nullptr, terminus.getEffecterAuxiliaryNames(0x94));
}

static std::string getSingleAssociationPath(
    const std::shared_ptr<NumericSensor>& sensor)
{
    const auto& assocs = sensor->associationDefinitionsIntf->associations();
    EXPECT_EQ(1u, assocs.size());
    if (assocs.empty())
    {
        return std::string{};
    }
    return std::get<2>(assocs.front());
}

TEST_F(TerminusTest, updateAssociationsNumericSensorInventoryCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000166");
    Terminus terminus(0x66, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("TerminusNumeric");
    systemInventoryPath() =
        "/xyz/openbmc_project/inventory/system/chassis/chassis66";
    terminus.setInstance(7);

    const std::string boardPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis66/board0"};
    const std::string modulePath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis66/"
        "HGX_ProcessorModule_7"};
    const std::string cpuPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis66/CPU_7"};
    const std::string explicitPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis66/"
        "explicit_sensor0"};

    inventoriesOf(terminus).emplace_back(boardPath, PLDM_ENTITY_SYS_BOARD, 1);
    inventoriesOf(terminus).emplace_back(modulePath, PLDM_ENTITY_PROC_IO_MODULE,
                                         7);
    inventoriesOf(terminus).emplace_back(cpuPath, PLDM_ENTITY_PROC, 7);
    inventoryParentsOf(terminus)[boardPath] = systemInventoryPath();
    inventoryParentsOf(terminus)[modulePath] = systemInventoryPath();
    inventoryParentsOf(terminus)[cpuPath] = modulePath;

    EntityInfo boardEntity{PLDM_PLATFORM_ENTITY_SYSTEM_CONTAINER_ID,
                           PLDM_ENTITY_SYS_BOARD, 1};
    EntityInfo moduleEntity{PLDM_PLATFORM_ENTITY_SYSTEM_CONTAINER_ID,
                            PLDM_ENTITY_PROC_IO_MODULE, 1};
    EntityInfo procUnderModule{30, PLDM_ENTITY_PROC, 1};
    EntityInfo procAtRoot{PLDM_PLATFORM_ENTITY_SYSTEM_CONTAINER_ID,
                          PLDM_ENTITY_PROC, 1};
    addAssociation(
        terminus, 1,
        std::make_pair(boardEntity, std::set<EntityInfo>{procUnderModule}));
    addAssociation(
        terminus, 2,
        std::make_pair(boardEntity, std::set<EntityInfo>{procUnderModule}));
    addAssociation(
        terminus, 30,
        std::make_pair(moduleEntity, std::set<EntityInfo>{procUnderModule}));
    addAssociation(terminus, 40,
                   std::make_pair(procAtRoot, std::set<EntityInfo>{}));
    addAssociation(terminus, 41,
                   std::make_pair(boardEntity, std::set<EntityInfo>{}));

    pldm::platform_mc::AuxiliaryNames directAuxNames{{{"en", "DirectNumeric"}}};
    terminus.sensorAuxNameOverwriteTbl[0x700] =
        std::make_tuple(directAuxNames, explicitPath);
    pldm::platform_mc::AuxiliaryNames moduleAuxNames{{{"en", "ModuleNumeric"}}};
    terminus.sensorAuxNameOverwriteTbl[0x702] =
        std::make_tuple(moduleAuxNames, std::string{});
    pldm::platform_mc::AuxiliaryNames countAuxNames{{{"en", "CountNumeric"}}};
    terminus.sensorAuxiliaryNamesTbl.emplace_back(
        std::make_shared<SensorAuxiliaryNames>(0x703, 1, countAuxNames));
    pldm::platform_mc::AuxiliaryNames countFallbackAuxNames{
        {{"en", "CountFallback"}}};
    terminus.sensorAuxiliaryNamesTbl.emplace_back(
        std::make_shared<SensorAuxiliaryNames>(0x704, 1,
                                               countFallbackAuxNames));

    std::string associationPath = systemInventoryPath();
    auto directPdr = makeNumericSensorValuePdrStruct(0x700);
    std::string directName{"direct_numeric_66"};
    auto directSensor =
        std::make_shared<NumericSensor>(terminus.getTid(), false, directPdr,
                                        directName, associationPath, nullptr);

    auto noAuxPdr = makeNumericSensorValuePdrStruct(0x701);
    std::string noAuxName{"no_aux_numeric_66"};
    auto noAuxSensor =
        std::make_shared<NumericSensor>(terminus.getTid(), false, noAuxPdr,
                                        noAuxName, associationPath, nullptr);

    auto modulePdr = makeNumericSensorValuePdrStruct(
        0x702, PLDM_ENTITY_PROC_IO_MODULE, 1, 30);
    std::string moduleName{"module_numeric_66"};
    auto moduleSensor =
        std::make_shared<NumericSensor>(terminus.getTid(), false, modulePdr,
                                        moduleName, associationPath, nullptr);

    auto countPdr =
        makeNumericSensorValuePdrStruct(0x703, PLDM_ENTITY_SYS_BOARD, 1, 40);
    countPdr->base_unit = PLDM_SENSOR_UNIT_COUNTS;
    std::string countName{"count_numeric_66"};
    auto countSensor =
        std::make_shared<NumericSensor>(terminus.getTid(), false, countPdr,
                                        countName, associationPath, nullptr);

    auto countFallbackPdr =
        makeNumericSensorValuePdrStruct(0x704, PLDM_ENTITY_SYS_BOARD, 1, 41);
    countFallbackPdr->base_unit = PLDM_SENSOR_UNIT_COUNTS;
    std::string countFallbackName{"count_fallback_66"};
    auto countFallbackSensor = std::make_shared<NumericSensor>(
        terminus.getTid(), false, countFallbackPdr, countFallbackName,
        associationPath, nullptr);

    terminus.numericSensors.emplace_back(directSensor);
    terminus.numericSensors.emplace_back(noAuxSensor);
    terminus.numericSensors.emplace_back(moduleSensor);
    terminus.numericSensors.emplace_back(countSensor);
    terminus.numericSensors.emplace_back(countFallbackSensor);

    terminusManager.numericSensorsWithoutAuxName = true;
    auto updateRc = syncWaitWithDbusIo(terminus.updateAssociations());
    ASSERT_TRUE(updateRc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*updateRc));

    EXPECT_EQ("DirectNumeric", directSensor->getSensorName());
    EXPECT_EQ(explicitPath, getSingleAssociationPath(directSensor));

    EXPECT_EQ("no_aux_numeric_66", noAuxSensor->getSensorName());
    EXPECT_NE(nullptr, noAuxSensor->valueIntf);
    EXPECT_EQ(boardPath, getSingleAssociationPath(noAuxSensor));

    EXPECT_EQ("ModuleNumeric", moduleSensor->getSensorName());
    EXPECT_EQ(cpuPath, getSingleAssociationPath(moduleSensor));

    EXPECT_EQ("TerminusNumeric_CountNumeric", countSensor->getSensorName());
    EXPECT_EQ(cpuPath, getSingleAssociationPath(countSensor));

    EXPECT_EQ("TerminusNumeric_CountFallback",
              countFallbackSensor->getSensorName());
    EXPECT_EQ(boardPath, getSingleAssociationPath(countFallbackSensor));
}

TEST_F(TerminusTest, updateAssociationsNumericSensorFallbackCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000167");
    Terminus terminus(0x67, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    systemInventoryPath() =
        "/xyz/openbmc_project/inventory/system/chassis/chassis67";
    terminus.setInstance(8);

    const std::string boardPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis67/board0"};
    const std::string modulePath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis67/"
        "HGX_ProcessorModule_8"};

    inventoriesOf(terminus).emplace_back(boardPath, PLDM_ENTITY_SYS_BOARD, 1);
    inventoriesOf(terminus).emplace_back(modulePath, PLDM_ENTITY_PROC_IO_MODULE,
                                         8);
    inventoryParentsOf(terminus)[boardPath] = systemInventoryPath();
    inventoryParentsOf(terminus)[modulePath] = systemInventoryPath();

    EntityInfo moduleEntity{PLDM_PLATFORM_ENTITY_SYSTEM_CONTAINER_ID,
                            PLDM_ENTITY_PROC_IO_MODULE, 1};
    addAssociation(
        terminus, 30,
        std::make_pair(moduleEntity, std::set<EntityInfo>{EntityInfo{
                                         30, PLDM_ENTITY_SYS_BOARD, 1}}));

    pldm::platform_mc::AuxiliaryNames moduleAuxNames{
        {{"en", "ModuleFallback"}}};
    terminus.sensorAuxNameOverwriteTbl[0x710] =
        std::make_tuple(moduleAuxNames, std::string{});
    pldm::platform_mc::AuxiliaryNames countAuxNames{
        {{"en", "CountMissingContainer"}}};
    terminus.sensorAuxiliaryNamesTbl.emplace_back(
        std::make_shared<SensorAuxiliaryNames>(0x711, 1, countAuxNames));

    std::string associationPath = systemInventoryPath();
    auto modulePdr = makeNumericSensorValuePdrStruct(
        0x710, PLDM_ENTITY_PROC_IO_MODULE, 1, 30);
    std::string moduleName{"module_fallback_67"};
    auto moduleSensor =
        std::make_shared<NumericSensor>(terminus.getTid(), false, modulePdr,
                                        moduleName, associationPath, nullptr);

    auto countPdr =
        makeNumericSensorValuePdrStruct(0x711, PLDM_ENTITY_SYS_BOARD, 1, 99);
    countPdr->base_unit = PLDM_SENSOR_UNIT_COUNTS;
    std::string countName{"count_missing_container_67"};
    auto countSensor =
        std::make_shared<NumericSensor>(terminus.getTid(), false, countPdr,
                                        countName, associationPath, nullptr);

    terminus.numericSensors.emplace_back(moduleSensor);
    terminus.numericSensors.emplace_back(countSensor);

    terminusManager.numericSensorsWithoutAuxName = true;
    auto updateRc = syncWaitWithDbusIo(terminus.updateAssociations());
    ASSERT_TRUE(updateRc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*updateRc));

    const auto& moduleAssocs =
        moduleSensor->associationDefinitionsIntf->associations();
    ASSERT_EQ(1u, moduleAssocs.size());
    EXPECT_EQ(modulePath, std::get<2>(moduleAssocs.front()));

    const auto& countAssocs =
        countSensor->associationDefinitionsIntf->associations();
    ASSERT_EQ(1u, countAssocs.size());
    EXPECT_EQ(boardPath, std::get<2>(countAssocs.front()));
}

TEST_F(TerminusTest, updateAssociationsFallbackGatesTelemetryCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000169");
    Terminus terminus(0x69, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("TerminusGate");
    systemInventoryPath() =
        "/xyz/openbmc_project/inventory/system/chassis/chassis69";
    terminus.setInstance(9);

    const std::string boardPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis69/board0"};
    const std::string cpuPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis69/CPU_9"};

    // Board inventory only — the CPU inventory is intentionally absent so
    // the PROC sensor degrades to the system-chassis fallback.
    inventoriesOf(terminus).emplace_back(boardPath, PLDM_ENTITY_SYS_BOARD, 1);
    inventoryParentsOf(terminus)[boardPath] = systemInventoryPath();

    std::string associationPath = systemInventoryPath();

    auto cpuPdr =
        makeNumericSensorValuePdrStruct(0x720, PLDM_ENTITY_PROC, 1, 50);
    std::string cpuName{"cpu_gate_69"};
    auto cpuSensor = std::make_shared<NumericSensor>(
        terminus.getTid(), false, cpuPdr, cpuName, associationPath, nullptr);

    auto boardPdr =
        makeNumericSensorValuePdrStruct(0x721, PLDM_ENTITY_SYS_BOARD, 1, 51);
    std::string boardName{"board_gate_69"};
    auto boardSensor =
        std::make_shared<NumericSensor>(terminus.getTid(), false, boardPdr,
                                        boardName, associationPath, nullptr);

    auto looseBoardPdr =
        makeNumericSensorValuePdrStruct(0x722, PLDM_ENTITY_SYS_BOARD, 2, 52);
    std::string looseBoardName{"loose_board_gate_69"};
    auto looseBoardSensor = std::make_shared<NumericSensor>(
        terminus.getTid(), false, looseBoardPdr, looseBoardName,
        associationPath, nullptr);

    terminus.numericSensors.emplace_back(cpuSensor);
    terminus.numericSensors.emplace_back(boardSensor);
    terminus.numericSensors.emplace_back(looseBoardSensor);

    // State sensors follow the same placeholder rule (port
    // Status/State/Health leak through state sets otherwise).
    StateSetData healthStateData =
        std::make_tuple(static_cast<uint16_t>(PLDM_STATESET_ID_HEALTHSTATE),
                        PossibleStates{PLDM_STATESET_HEALTH_STATE_NORMAL,
                                       PLDM_STATESET_HEALTH_STATE_CRITICAL});
    auto cpuStateSensor = std::make_shared<StateSensor>(
        terminus.getTid(), false, 0x723,
        StateSetInfo{EntityInfo{50, PLDM_ENTITY_PROC, 1},
                     std::vector<StateSetData>{healthStateData}},
        nullptr, associationPath, nullptr);
    auto boardStateSensor = std::make_shared<StateSensor>(
        terminus.getTid(), false, 0x724,
        StateSetInfo{EntityInfo{1, PLDM_ENTITY_SYS_BOARD, 1},
                     std::vector<StateSetData>{healthStateData}},
        nullptr, associationPath, nullptr);
    auto looseBoardStateSensor = std::make_shared<StateSensor>(
        terminus.getTid(), false, 0x725,
        StateSetInfo{EntityInfo{1, PLDM_ENTITY_SYS_BOARD, 2},
                     std::vector<StateSetData>{healthStateData}},
        nullptr, associationPath, nullptr);

    // PCIe-link port state sensor (LinkState on PCI_EXPRESS_BUS). The link
    // has no EM inventory of its own, so findInventory resolves it through
    // its CPU container; while the CPU inventory is absent that walk
    // degrades to the system chassis and the sensor must stay gated, or
    // its Status/State telemetry freezes under the chassis in shmem.
    const EntityInfo cpuContainerEntity{50, PLDM_ENTITY_PROC, 1};
    const EntityInfo pcieLinkEntity{60, PLDM_ENTITY_PCI_EXPRESS_BUS, 1};
    addAssociation(terminus, 60,
                   std::make_pair(cpuContainerEntity,
                                  std::set<EntityInfo>{pcieLinkEntity}));
    StateSetData linkStateData =
        std::make_tuple(static_cast<uint16_t>(PLDM_STATESET_ID_LINKSTATE),
                        PossibleStates{PLDM_STATESET_LINK_STATE_DISCONNECTED,
                                       PLDM_STATESET_LINK_STATE_CONNECTED});
    auto pcieLinkStateSensor = std::make_shared<StateSensor>(
        terminus.getTid(), false, 0x726,
        StateSetInfo{pcieLinkEntity, std::vector<StateSetData>{linkStateData}},
        nullptr, associationPath, nullptr);

    terminus.stateSensors.emplace_back(cpuStateSensor);
    terminus.stateSensors.emplace_back(boardStateSensor);
    terminus.stateSensors.emplace_back(looseBoardStateSensor);
    terminus.stateSensors.emplace_back(pcieLinkStateSensor);

    terminusManager.numericSensorsWithoutAuxName = true;
    auto updateRc = syncWaitWithDbusIo(terminus.updateAssociations());
    ASSERT_TRUE(updateRc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*updateRc));

    // PROC sensor fell back to the system chassis: telemetry gate must stay
    // closed so a wrong metricProperty URI is never frozen into shmem.
    EXPECT_EQ(systemInventoryPath(), getSingleAssociationPath(cpuSensor));
    EXPECT_TRUE(cpuSensor->isDefaultInventoryAssociated());

    // Sensor resolving to real inventory: gate open.
    EXPECT_EQ(boardPath, getSingleAssociationPath(boardSensor));
    EXPECT_FALSE(boardSensor->isDefaultInventoryAssociated());

    // Non-dedicated entity type on the system chassis is a legitimate home:
    // gate stays open so baseboard sensors keep pushing telemetry.
    EXPECT_EQ(systemInventoryPath(),
              getSingleAssociationPath(looseBoardSensor));
    EXPECT_FALSE(looseBoardSensor->isDefaultInventoryAssociated());

    // State sensors: same rule. The PROC state sensor fell back to the
    // system chassis: state-set telemetry stays gated, while the entity id
    // keeps the fallback attribution so sensor events are still logged
    // instead of being dropped by handleSensorEvent's empty-name check.
    EXPECT_TRUE(cpuStateSensor->isDefaultInventoryAssociated());
    EXPECT_EQ("chassis69", cpuStateSensor->getAssociationEntityId());

    // State sensor resolving to real inventory: gate open.
    EXPECT_FALSE(boardStateSensor->isDefaultInventoryAssociated());
    EXPECT_EQ("board0", boardStateSensor->getAssociationEntityId());

    // Non-dedicated state sensor on the system chassis: gate open.
    EXPECT_FALSE(looseBoardStateSensor->isDefaultInventoryAssociated());
    EXPECT_EQ("chassis69", looseBoardStateSensor->getAssociationEntityId());

    // PCIe-link state sensor resolved through the missing CPU container to
    // the system chassis: gated (otherwise leaks as
    // ...PCIeBus_0_PCIeLink_N#/Status/State under the chassis).
    EXPECT_TRUE(pcieLinkStateSensor->isDefaultInventoryAssociated());
    EXPECT_EQ("chassis69", pcieLinkStateSensor->getAssociationEntityId());

    // The ProcessorModule inventory appears first (EM publishes module and
    // CPU as separate objects): the PROC sensor now resolves one level up
    // to the module, which is still not its dedicated home — the gate must
    // stay closed or the first shmem insert freezes the URI under
    // HGX_ProcessorModule_x instead of the CPU.
    const std::string modulePath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis69/module9"};
    const EntityInfo moduleEntity{40, PLDM_ENTITY_PROC_IO_MODULE, 9};
    inventoriesOf(terminus).emplace_back(modulePath, PLDM_ENTITY_PROC_IO_MODULE,
                                         9);
    inventoryParentsOf(terminus)[modulePath] = systemInventoryPath();
    addAssociation(
        terminus, 50,
        std::make_pair(moduleEntity, std::set<EntityInfo>{cpuContainerEntity}));
    updateRc = syncWaitWithDbusIo(terminus.updateAssociations());
    ASSERT_TRUE(updateRc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*updateRc));

    EXPECT_EQ(modulePath, getSingleAssociationPath(cpuSensor));
    EXPECT_TRUE(cpuSensor->isDefaultInventoryAssociated());
    EXPECT_TRUE(cpuStateSensor->isDefaultInventoryAssociated());
    EXPECT_EQ("module9", cpuStateSensor->getAssociationEntityId());
    EXPECT_TRUE(pcieLinkStateSensor->isDefaultInventoryAssociated());

    // CPU inventory shows up later (refreshAssociations path): the real
    // parent resolves and the gate opens.
    inventoriesOf(terminus).emplace_back(cpuPath, PLDM_ENTITY_PROC, 9);
    inventoryParentsOf(terminus)[cpuPath] = boardPath;
    updateRc = syncWaitWithDbusIo(terminus.updateAssociations());
    ASSERT_TRUE(updateRc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*updateRc));

    EXPECT_EQ(cpuPath, getSingleAssociationPath(cpuSensor));
    EXPECT_FALSE(cpuSensor->isDefaultInventoryAssociated());

    EXPECT_FALSE(cpuStateSensor->isDefaultInventoryAssociated());
    EXPECT_EQ("CPU_9", cpuStateSensor->getAssociationEntityId());

    // The PCIe link re-resolves through its CPU container to the real
    // inventory: gate opens without a daemon restart.
    EXPECT_FALSE(pcieLinkStateSensor->isDefaultInventoryAssociated());
    EXPECT_EQ("CPU_9", pcieLinkStateSensor->getAssociationEntityId());
}

TEST_F(TerminusTest, updateAssociationsStateSensorInventoryCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000168");
    Terminus terminus(0x68, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    systemInventoryPath() =
        "/xyz/openbmc_project/inventory/system/chassis/chassis68";
    terminus.setInstance(5);

    const std::string boardPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis68/board0"};
    const std::string cpuPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis68/CPU_5"};
    const std::string dimm1Path{
        "/xyz/openbmc_project/inventory/system/chassis/chassis68/DIMM_1"};
    const std::string dimm2Path{
        "/xyz/openbmc_project/inventory/system/chassis/chassis68/DIMM_2"};
    const std::string dimm3Path{
        "/xyz/openbmc_project/inventory/system/chassis/chassis68/DIMM_3"};
    const std::string explicitStatePath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis68/"
        "explicit_state0"};

    inventoriesOf(terminus).emplace_back(boardPath, PLDM_ENTITY_SYS_BOARD, 1);
    inventoriesOf(terminus).emplace_back(cpuPath, PLDM_ENTITY_PROC, 5);
    inventoriesOf(terminus).emplace_back(dimm1Path,
                                         PLDM_ENTITY_MEMORY_CONTROLLER, 1);
    inventoriesOf(terminus).emplace_back(dimm2Path,
                                         PLDM_ENTITY_MEMORY_CONTROLLER, 2);
    inventoriesOf(terminus).emplace_back(dimm3Path,
                                         PLDM_ENTITY_MEMORY_CONTROLLER, 3);
    inventoryParentsOf(terminus)[boardPath] = systemInventoryPath();
    inventoryParentsOf(terminus)[cpuPath] = systemInventoryPath();
    inventoryParentsOf(terminus)[dimm1Path] = cpuPath;
    inventoryParentsOf(terminus)[dimm2Path] = boardPath;
    inventoryParentsOf(terminus)[dimm3Path] = boardPath;

    EntityInfo boardEntity{PLDM_PLATFORM_ENTITY_SYSTEM_CONTAINER_ID,
                           PLDM_ENTITY_SYS_BOARD, 1};
    EntityInfo procEntity{PLDM_PLATFORM_ENTITY_SYSTEM_CONTAINER_ID,
                          PLDM_ENTITY_PROC, 1};
    addAssociation(terminus, 1,
                   std::make_pair(boardEntity, std::set<EntityInfo>{}));
    addAssociation(terminus, 50,
                   std::make_pair(procEntity, std::set<EntityInfo>{}));
    addAssociation(terminus, 51,
                   std::make_pair(boardEntity, std::set<EntityInfo>{}));

    pldm::platform_mc::AuxiliaryNames explicitStateNames{
        {{"en", "ExplicitState"}}};
    terminus.sensorAuxNameOverwriteTbl[0x800] =
        std::make_tuple(explicitStateNames, explicitStatePath);

    StateSetData healthStateData =
        std::make_tuple(static_cast<uint16_t>(PLDM_STATESET_ID_HEALTHSTATE),
                        PossibleStates{PLDM_STATESET_HEALTH_STATE_NORMAL,
                                       PLDM_STATESET_HEALTH_STATE_CRITICAL});
    StateSetData performanceStateData =
        std::make_tuple(static_cast<uint16_t>(PLDM_STATESET_ID_PERFORMANCE),
                        PossibleStates{PLDM_STATESET_PERFORMANCE_NORMAL,
                                       PLDM_STATESET_PERFORMANCE_THROTTLED});

    std::string associationPath = systemInventoryPath();
    auto explicitStateSensor = std::make_shared<StateSensor>(
        terminus.getTid(), false, 0x800,
        makeSingleStateSetInfo(PLDM_ENTITY_SYS_BOARD,
                               PLDM_STATESET_ID_HEALTHSTATE),
        nullptr, associationPath, nullptr);
    auto memGlobalSensor = std::make_shared<StateSensor>(
        terminus.getTid(), false, 0x801,
        StateSetInfo{EntityInfo{50, PLDM_ENTITY_MEMORY_CONTROLLER, 1},
                     std::vector<StateSetData>{healthStateData}},
        nullptr, associationPath, nullptr);
    auto memPerformanceSensor = std::make_shared<StateSensor>(
        terminus.getTid(), false, 0x802,
        StateSetInfo{EntityInfo{50, PLDM_ENTITY_MEMORY_CONTROLLER, 1},
                     std::vector<StateSetData>{performanceStateData}},
        nullptr, associationPath, nullptr);
    auto memBoardSensor = std::make_shared<StateSensor>(
        terminus.getTid(), false, 0x803,
        StateSetInfo{EntityInfo{51, PLDM_ENTITY_MEMORY_CONTROLLER, 2},
                     std::vector<StateSetData>{healthStateData}},
        nullptr, associationPath, nullptr);
    auto memMissingContainerSensor = std::make_shared<StateSensor>(
        terminus.getTid(), false, 0x804,
        StateSetInfo{EntityInfo{52, PLDM_ENTITY_MEMORY_CONTROLLER, 3},
                     std::vector<StateSetData>{healthStateData}},
        nullptr, associationPath, nullptr);

    terminus.stateSensors.emplace_back(explicitStateSensor);
    terminus.stateSensors.emplace_back(memGlobalSensor);
    terminus.stateSensors.emplace_back(memPerformanceSensor);
    terminus.stateSensors.emplace_back(memBoardSensor);
    terminus.stateSensors.emplace_back(memMissingContainerSensor);

    auto updateRc = syncWaitWithDbusIo(terminus.updateAssociations());
    ASSERT_TRUE(updateRc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*updateRc));

    EXPECT_EQ("explicit_state0", explicitStateSensor->getAssociationEntityId());
    EXPECT_EQ("CPU_5", memGlobalSensor->getAssociationEntityId());
    EXPECT_EQ("DIMM_1", memPerformanceSensor->getAssociationEntityId());
    EXPECT_EQ("DIMM_2", memBoardSensor->getAssociationEntityId());
    EXPECT_EQ("DIMM_3", memMissingContainerSensor->getAssociationEntityId());
}

#ifdef OEM_NVIDIA
TEST_F(TerminusTest, nvidiaInitTerminusPowerCapAndStorageCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000157");
    Terminus terminus(0x57, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis57"};

    auto numericEffecterPdr = makeNumericEffecterValuePdrStruct(0x710);
    std::string numericEffecterName{"oem_numeric_effecter_710"};
    auto numericEffecter = std::make_shared<NumericEffecter>(
        terminus.getTid(), false, numericEffecterPdr, numericEffecterName,
        associationPath, terminusManager);
    terminus.numericEffecters.emplace_back(numericEffecter);

    auto stateInfo = makeSingleStateSetInfo(PLDM_ENTITY_SYS_BOARD,
                                            PLDM_STATESET_ID_BOOT_REQUEST);
    auto stateEffecter = std::make_shared<StateEffecter>(
        terminus.getTid(), false, 0x711, stateInfo, nullptr, associationPath,
        terminusManager);
    terminus.stateEffecters.emplace_back(stateEffecter);

    nvidia::nvidia_oem_effecter_powercap_pdr powerCapPdr{};
    powerCapPdr.terminus_handle = 1;
    powerCapPdr.oem_pdr_type = static_cast<uint8_t>(
        nvidia::NvidiaOemPdrType::NVIDIA_OEM_PDR_TYPE_EFFECTER_POWERCAP);
    powerCapPdr.oem_effecter_powercap = static_cast<uint8_t>(
        nvidia::OemPowerCapPersistence::OEM_POWERCAP_TDP_NONVOLATILE);
    powerCapPdr.associated_effecterid = 0x710;

    nvidia::nvidia_oem_effecter_storage_pdr storagePdr{};
    storagePdr.terminus_handle = 1;
    storagePdr.oem_pdr_type = static_cast<uint8_t>(
        nvidia::NvidiaOemPdrType::NVIDIA_OEM_PDR_TYPE_EFFECTER_STORAGE);
    storagePdr.oem_effecter_storage = static_cast<uint8_t>(
        nvidia::OemStorageSecureState::OEM_STORAGE_SECURE_VARIABLE);
    storagePdr.associated_effecterid = 0x711;

    auto truncatedPdrData = structToBytes(powerCapPdr);
    truncatedPdrData.resize(sizeof(nvidia::nvidia_oem_pdr));

    nvidia::nvidia_oem_pdr unknownTypePdr{};
    unknownTypePdr.terminus_handle = 1;
    unknownTypePdr.oem_pdr_type = 0xFF;

    // OemRecordId must match the effecter IDs (0x710/0x711) because
    // processEffecterPowerCapPdr/processEffecterStoragePdr now compare
    // effecter->effecterId against the PLDM OEM PDR header's oemRecordId
    // (not the vendor-specific associated_effecterid).
    terminus.oemPdrs.emplace_back(static_cast<uint32_t>(0xFFFF),
                                  static_cast<OemRecordId>(0x710),
                                  structToBytes(powerCapPdr));
    terminus.oemPdrs.emplace_back(
        nvidia::NvidiaIana, static_cast<OemRecordId>(2), truncatedPdrData);
    terminus.oemPdrs.emplace_back(nvidia::NvidiaIana,
                                  static_cast<OemRecordId>(0x710),
                                  structToBytes(powerCapPdr));
    terminus.oemPdrs.emplace_back(nvidia::NvidiaIana,
                                  static_cast<OemRecordId>(0x711),
                                  structToBytes(storagePdr));
    terminus.oemPdrs.emplace_back(nvidia::NvidiaIana,
                                  static_cast<OemRecordId>(5),
                                  structToBytes(unknownTypePdr));

    nvidia::nvidiaInitTerminus(terminus);

    ASSERT_EQ(1u, numericEffecter->oemIntfs.size());
    auto persistenceIntf =
        std::dynamic_pointer_cast<nvidia::OemPersistenceIntf>(
            numericEffecter->oemIntfs[0]);
    ASSERT_NE(nullptr, persistenceIntf);
    EXPECT_TRUE(persistenceIntf->persistent());

    ASSERT_EQ(1u, stateEffecter->oemIntfs.size());
    auto* storageIntf =
        dynamic_cast<nvidia::OemStorageIntf*>(stateEffecter->oemIntfs[0].get());
    ASSERT_NE(nullptr, storageIntf);
    EXPECT_TRUE(storageIntf->secure());
}

TEST_F(TerminusTest, nvidiaInitTerminusSkipsTooSmallCommonPdrCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000015d");
    Terminus terminus(0x5D, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis5D"};

    auto numericEffecterPdr = makeNumericEffecterValuePdrStruct(0x712);
    std::string numericEffecterName{"oem_numeric_effecter_712"};
    auto numericEffecter = std::make_shared<NumericEffecter>(
        terminus.getTid(), false, numericEffecterPdr, numericEffecterName,
        associationPath, terminusManager);
    terminus.numericEffecters.emplace_back(numericEffecter);

    nvidia::nvidia_oem_effecter_powercap_pdr powerCapPdr{};
    powerCapPdr.terminus_handle = 1;
    powerCapPdr.oem_pdr_type = static_cast<uint8_t>(
        nvidia::NvidiaOemPdrType::NVIDIA_OEM_PDR_TYPE_EFFECTER_POWERCAP);
    powerCapPdr.oem_effecter_powercap = static_cast<uint8_t>(
        nvidia::OemPowerCapPersistence::OEM_POWERCAP_TDP_NONVOLATILE);
    powerCapPdr.associated_effecterid = 0x712;

    std::vector<uint8_t> tooSmallPdr(sizeof(nvidia::nvidia_oem_pdr) - 1, 0xAA);
    terminus.oemPdrs.emplace_back(nvidia::NvidiaIana,
                                  static_cast<OemRecordId>(1), tooSmallPdr);
    terminus.oemPdrs.emplace_back(nvidia::NvidiaIana,
                                  static_cast<OemRecordId>(0x712),
                                  structToBytes(powerCapPdr));

    nvidia::nvidiaInitTerminus(terminus);

    ASSERT_EQ(1u, numericEffecter->oemIntfs.size());
    auto persistenceIntf =
        std::dynamic_pointer_cast<nvidia::OemPersistenceIntf>(
            numericEffecter->oemIntfs[0]);
    ASSERT_NE(nullptr, persistenceIntf);
    EXPECT_TRUE(persistenceIntf->persistent());
}

TEST_F(TerminusTest, nvidiaInitTerminusSkipsTooSmallTypedPdrCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000015e");
    Terminus terminus(0x5E, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis5E"};

    auto numericEffecterPdr = makeNumericEffecterValuePdrStruct(0x715);
    std::string numericEffecterName{"oem_numeric_effecter_715"};
    auto numericEffecter = std::make_shared<NumericEffecter>(
        terminus.getTid(), false, numericEffecterPdr, numericEffecterName,
        associationPath, terminusManager);
    terminus.numericEffecters.emplace_back(numericEffecter);

    auto stateInfo = makeSingleStateSetInfo(PLDM_ENTITY_SYS_BOARD,
                                            PLDM_STATESET_ID_BOOT_REQUEST);
    auto stateEffecter = std::make_shared<StateEffecter>(
        terminus.getTid(), false, 0x716, stateInfo, nullptr, associationPath,
        terminusManager);
    terminus.stateEffecters.emplace_back(stateEffecter);

    nvidia::nvidia_oem_effecter_powercap_pdr powerCapPdr{};
    powerCapPdr.terminus_handle = 1;
    powerCapPdr.oem_pdr_type = static_cast<uint8_t>(
        nvidia::NvidiaOemPdrType::NVIDIA_OEM_PDR_TYPE_EFFECTER_POWERCAP);
    powerCapPdr.oem_effecter_powercap = static_cast<uint8_t>(
        nvidia::OemPowerCapPersistence::OEM_POWERCAP_TDP_NONVOLATILE);
    powerCapPdr.associated_effecterid = 0x715;

    nvidia::nvidia_oem_effecter_storage_pdr storagePdr{};
    storagePdr.terminus_handle = 1;
    storagePdr.oem_pdr_type = static_cast<uint8_t>(
        nvidia::NvidiaOemPdrType::NVIDIA_OEM_PDR_TYPE_EFFECTER_STORAGE);
    storagePdr.oem_effecter_storage = static_cast<uint8_t>(
        nvidia::OemStorageSecureState::OEM_STORAGE_SECURE_VARIABLE);
    storagePdr.associated_effecterid = 0x716;

    auto truncatedPowerCap = structToBytes(powerCapPdr);
    truncatedPowerCap.resize(
        sizeof(nvidia::nvidia_oem_effecter_powercap_pdr) - 1);
    auto truncatedStorage = structToBytes(storagePdr);
    truncatedStorage.resize(
        sizeof(nvidia::nvidia_oem_effecter_storage_pdr) - 1);

    terminus.oemPdrs.emplace_back(
        nvidia::NvidiaIana, static_cast<OemRecordId>(1), truncatedPowerCap);
    terminus.oemPdrs.emplace_back(
        nvidia::NvidiaIana, static_cast<OemRecordId>(2), truncatedStorage);
    terminus.oemPdrs.emplace_back(nvidia::NvidiaIana,
                                  static_cast<OemRecordId>(0x715),
                                  structToBytes(powerCapPdr));
    terminus.oemPdrs.emplace_back(nvidia::NvidiaIana,
                                  static_cast<OemRecordId>(0x716),
                                  structToBytes(storagePdr));

    nvidia::nvidiaInitTerminus(terminus);

    ASSERT_EQ(1u, numericEffecter->oemIntfs.size());
    EXPECT_NE(nullptr, std::dynamic_pointer_cast<nvidia::OemPersistenceIntf>(
                           numericEffecter->oemIntfs[0]));

    ASSERT_EQ(1u, stateEffecter->oemIntfs.size());
    EXPECT_NE(nullptr, dynamic_cast<nvidia::OemStorageIntf*>(
                           stateEffecter->oemIntfs[0].get()));
}

TEST_F(TerminusTest, nvidiaInitTerminusVolatilePowerCapCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000157");
    Terminus terminus(0x5A, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis5A"};

    auto numericEffecterPdr = makeNumericEffecterValuePdrStruct(0x713);
    std::string numericEffecterName{"oem_numeric_effecter_713"};
    auto numericEffecter = std::make_shared<NumericEffecter>(
        terminus.getTid(), false, numericEffecterPdr, numericEffecterName,
        associationPath, terminusManager);
    terminus.numericEffecters.emplace_back(numericEffecter);

    nvidia::nvidia_oem_effecter_powercap_pdr powerCapPdr{};
    powerCapPdr.terminus_handle = 1;
    powerCapPdr.oem_pdr_type = static_cast<uint8_t>(
        nvidia::NvidiaOemPdrType::NVIDIA_OEM_PDR_TYPE_EFFECTER_POWERCAP);
    powerCapPdr.oem_effecter_powercap = static_cast<uint8_t>(
        nvidia::OemPowerCapPersistence::OEM_POWERCAP_TDP_VOLATILE);
    powerCapPdr.associated_effecterid = 0x713;

    terminus.oemPdrs.emplace_back(nvidia::NvidiaIana,
                                  static_cast<OemRecordId>(0x713),
                                  structToBytes(powerCapPdr));

    nvidia::nvidiaInitTerminus(terminus);

    ASSERT_EQ(1u, numericEffecter->oemIntfs.size());
    auto persistenceIntf =
        std::dynamic_pointer_cast<nvidia::OemPersistenceIntf>(
            numericEffecter->oemIntfs[0]);
    ASSERT_NE(nullptr, persistenceIntf);
    EXPECT_FALSE(persistenceIntf->persistent());
}

TEST_F(TerminusTest, nvidiaInitTerminusStorageNonSecureCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000015b");
    Terminus terminus(0x5B, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis5B"};

    auto stateInfo = makeSingleStateSetInfo(PLDM_ENTITY_SYS_BOARD,
                                            PLDM_STATESET_ID_BOOT_REQUEST);
    auto stateEffecter = std::make_shared<StateEffecter>(
        terminus.getTid(), false, 0x714, stateInfo, nullptr, associationPath,
        terminusManager);
    terminus.stateEffecters.emplace_back(stateEffecter);

    nvidia::nvidia_oem_effecter_storage_pdr storagePdr{};
    storagePdr.terminus_handle = 1;
    storagePdr.oem_pdr_type = static_cast<uint8_t>(
        nvidia::NvidiaOemPdrType::NVIDIA_OEM_PDR_TYPE_EFFECTER_STORAGE);
    storagePdr.oem_effecter_storage = static_cast<uint8_t>(
        nvidia::OemStorageSecureState::OEM_STORAGE_NONSECURE_VARIABLE);
    storagePdr.associated_effecterid = 0x714;

    terminus.oemPdrs.emplace_back(nvidia::NvidiaIana,
                                  static_cast<OemRecordId>(0x714),
                                  structToBytes(storagePdr));

    nvidia::nvidiaInitTerminus(terminus);

    ASSERT_EQ(1u, stateEffecter->oemIntfs.size());
    auto* storageIntf =
        dynamic_cast<nvidia::OemStorageIntf*>(stateEffecter->oemIntfs[0].get());
    ASSERT_NE(nullptr, storageIntf);
    EXPECT_FALSE(storageIntf->secure());
}

TEST_F(TerminusTest, nvidiaInitTerminusEmptyCollectionsCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000015c");
    Terminus terminus(0x5C, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    nvidia::nvidiaInitTerminus(terminus);

    EXPECT_TRUE(terminus.stateEffecters.empty());
    EXPECT_TRUE(terminus.numericEffecters.empty());
    EXPECT_TRUE(terminus.stateSensors.empty());
}

TEST_F(TerminusTest, nvidiaRemoteDebugAndStaticPowerHintCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000158");
    Terminus terminus(0x58, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis58"};

    auto debugEffecterInfo = makeDebugStateSetInfo(PLDM_ENTITY_SYS_BOARD, 6);
    auto debugSensorInfo = makeDebugStateSetInfo(PLDM_ENTITY_SYS_BOARD, 6);
    auto debugStateEffecter = std::make_shared<StateEffecter>(
        terminus.getTid(), false, 0x720, debugEffecterInfo, nullptr,
        associationPath, terminusManager);
    auto debugStateSensor = std::make_shared<StateSensor>(
        terminus.getTid(), false, 0x721, debugSensorInfo, nullptr,
        associationPath, nullptr);
    terminus.stateEffecters.emplace_back(debugStateEffecter);
    terminus.stateSensors.emplace_back(debugStateSensor);

    auto createNumericEffecter =
        [&](uint16_t effecterId, uint8_t baseUnit, uint8_t minValue,
            uint8_t maxValue, const std::string& effecterName) {
            auto pdr = makeNumericEffecterValuePdrStruct(effecterId);
            pdr->base_unit = baseUnit;
            pdr->min_settable.value_u8 = minValue;
            pdr->max_settable.value_u8 = maxValue;
            std::string name = effecterName;
            auto effecter = std::make_shared<NumericEffecter>(
                terminus.getTid(), false, pdr, name, associationPath,
                terminusManager);
            terminus.numericEffecters.emplace_back(effecter);
            return effecter;
        };

    auto remoteDebugNumericEffecter = createNumericEffecter(
        0x722, PLDM_SENSOR_UNIT_MINUTES, 1, 60, "remote_debug_timeout");
    auto staticPowerTemperatureEffecter = createNumericEffecter(
        0x723, PLDM_SENSOR_UNIT_DEGRESS_C, 10, 80, "static_power_temp");
    auto staticPowerWorkloadEffecter = createNumericEffecter(
        0x724, PLDM_SENSOR_UNIT_NONE, 1, 100, "static_power_workload");
    auto staticPowerClockEffecter = createNumericEffecter(
        0x725, PLDM_SENSOR_UNIT_HERTZ, 20, 200, "static_power_clock");
    auto staticPowerPowerEffecter = createNumericEffecter(
        0x726, PLDM_SENSOR_UNIT_WATTS, 5, 250, "static_power_power");

    nvidia::nvidiaInitTerminus(terminus);

    ASSERT_EQ(1u, debugStateEffecter->oemIntfs.size());
    auto* remoteDebugIntf = dynamic_cast<oem_nvidia::OemRemoteDebugIntf*>(
        debugStateEffecter->oemIntfs[0].get());
    ASSERT_NE(nullptr, remoteDebugIntf);

    debugStateSensor->stateSets[0]->setValue(
        PLDM_STATE_SET_DEBUG_STATE_ENABLED);
    debugStateSensor->stateSets[1]->setValue(
        PLDM_STATE_SET_DEBUG_STATE_DISABLED);
    debugStateSensor->stateSets[2]->setValue(
        PLDM_STATE_SET_DEBUG_STATE_OFFLINE);
    debugStateSensor->stateSets[3]->setValue(0xFE);
    debugStateSensor->stateSets[4]->setValue(
        PLDM_STATE_SET_DEBUG_STATE_ENABLED);
    debugStateSensor->stateSets[5]->setValue(
        PLDM_STATE_SET_DEBUG_STATE_ENABLED);
    for (auto& stateSet : debugStateEffecter->stateSets)
    {
        stateSet->setOpState(EFFECTER_OPER_STATE_ENABLED_NOUPDATEPENDING);
    }
    debugStateEffecter->stateSets[4]->setOpState(
        EFFECTER_OPER_STATE_ENABLED_UPDATEPENDING);

    EXPECT_EQ(oem_nvidia::DebugState::Enabled, remoteDebugIntf->jtagDebug());
    EXPECT_EQ(oem_nvidia::DebugState::Disabled, remoteDebugIntf->deviceDebug());
    EXPECT_EQ(oem_nvidia::DebugState::Offline,
              remoteDebugIntf->securePrivilegeNonInvasiveDebug());
    EXPECT_EQ(oem_nvidia::DebugState::Unknown,
              remoteDebugIntf->securePrivilegeInvasiveDebug());
    EXPECT_EQ(oem_nvidia::DebugState::Pending,
              remoteDebugIntf->nonInvasiveDebug());
    EXPECT_EQ(oem_nvidia::DebugState::Enabled,
              remoteDebugIntf->invasiveDebug());
    EXPECT_EQ(0, remoteDebugIntf->toCompId(oem_nvidia::DebugPolicy::JtagDebug));
    EXPECT_EQ(1,
              remoteDebugIntf->toCompId(oem_nvidia::DebugPolicy::DeviceDebug));
    EXPECT_EQ(2, remoteDebugIntf->toCompId(
                     oem_nvidia::DebugPolicy::SecurePrivilegeNonInvasiveDebug));
    EXPECT_EQ(3, remoteDebugIntf->toCompId(
                     oem_nvidia::DebugPolicy::SecurePrivilegeInvasiveDebug));
    EXPECT_EQ(4, remoteDebugIntf->toCompId(
                     oem_nvidia::DebugPolicy::NonInvasiveDebug));
    EXPECT_EQ(
        5, remoteDebugIntf->toCompId(oem_nvidia::DebugPolicy::InvasiveDebug));
    EXPECT_EQ(255, remoteDebugIntf->toCompId(
                       static_cast<oem_nvidia::DebugPolicy>(0xFF)));
    EXPECT_EQ(oem_nvidia::DebugState::Unknown,
              remoteDebugIntf->toDebugState(0xFF));

    remoteDebugIntf->timeout(17, true);
    (void)remoteDebugIntf->timeout();

    EXPECT_THROW(
        remoteDebugIntf->enable({static_cast<oem_nvidia::DebugPolicy>(0xFF)}),
        sdbusplus::xyz::openbmc_project::Common::Error::InvalidArgument);
    EXPECT_THROW(
        remoteDebugIntf->disable({static_cast<oem_nvidia::DebugPolicy>(0xFF)}),
        sdbusplus::xyz::openbmc_project::Common::Error::InvalidArgument);
    EXPECT_THROW(
        remoteDebugIntf->enable(
            {oem_nvidia::DebugPolicy::SecurePrivilegeNonInvasiveDebug}),
        sdbusplus::xyz::openbmc_project::Common::Error::NotAllowed);
    EXPECT_THROW(
        remoteDebugIntf->disable(
            {oem_nvidia::DebugPolicy::SecurePrivilegeNonInvasiveDebug}),
        sdbusplus::xyz::openbmc_project::Common::Error::NotAllowed);

    debugStateSensor->stateSets[2]->setValue(
        PLDM_STATE_SET_DEBUG_STATE_ENABLED);
    EXPECT_NO_THROW(remoteDebugIntf->enable(
        {oem_nvidia::DebugPolicy::JtagDebug,
         oem_nvidia::DebugPolicy::DeviceDebug}));
    EXPECT_NO_THROW(remoteDebugIntf->disable(
        {oem_nvidia::DebugPolicy::JtagDebug,
         oem_nvidia::DebugPolicy::DeviceDebug}));
    EXPECT_NO_THROW(remoteDebugIntf->enable(
        {oem_nvidia::DebugPolicy::SecurePrivilegeNonInvasiveDebug,
         oem_nvidia::DebugPolicy::SecurePrivilegeInvasiveDebug,
         oem_nvidia::DebugPolicy::NonInvasiveDebug,
         oem_nvidia::DebugPolicy::InvasiveDebug}));
    EXPECT_NO_THROW(remoteDebugIntf->disable(
        {oem_nvidia::DebugPolicy::SecurePrivilegeNonInvasiveDebug,
         oem_nvidia::DebugPolicy::SecurePrivilegeInvasiveDebug,
         oem_nvidia::DebugPolicy::NonInvasiveDebug,
         oem_nvidia::DebugPolicy::InvasiveDebug}));

    ASSERT_EQ(1u, staticPowerPowerEffecter->oemIntfs.size());
    auto staticPowerIntf = std::dynamic_pointer_cast<OemStaticPowerHintInft>(
        staticPowerPowerEffecter->oemIntfs[0]);
    ASSERT_NE(nullptr, staticPowerIntf);

    const auto maxClock = staticPowerIntf->maxCpuClockFrequency();
    const auto minClock = staticPowerIntf->minCpuClockFrequency();
    const auto maxWorkload = staticPowerIntf->maxWorkloadFactor();
    const auto minWorkload = staticPowerIntf->minWorkloadFactor();
    const auto maxTemperature = staticPowerIntf->maxTemperature();
    const auto minTemperature = staticPowerIntf->minTemperature();
    const auto minCores = staticPowerIntf->minNumberOfCores();

    EXPECT_GT(maxClock, minClock);
    EXPECT_GT(maxWorkload, minWorkload);
    EXPECT_GT(maxTemperature, minTemperature);

    EXPECT_THROW(
        staticPowerIntf->estimatePower(maxClock + 1, minWorkload,
                                       minTemperature, minCores),
        sdbusplus::xyz::openbmc_project::Common::Error::InvalidArgument);
    EXPECT_THROW(
        staticPowerIntf->estimatePower(minClock, maxWorkload + 1,
                                       minTemperature, minCores),
        sdbusplus::xyz::openbmc_project::Common::Error::InvalidArgument);
    EXPECT_THROW(
        staticPowerIntf->estimatePower(minClock, minWorkload,
                                       maxTemperature + 1, minCores),
        sdbusplus::xyz::openbmc_project::Common::Error::InvalidArgument);

    const double validClock = (maxClock + minClock) / 2.0;
    const double validWorkload = (maxWorkload + minWorkload) / 2.0;
    const double validTemperature = (maxTemperature + minTemperature) / 2.0;

    EXPECT_NO_THROW(staticPowerIntf->estimatePower(validClock, validWorkload,
                                                   validTemperature, minCores));
    runEventLoopForMilliseconds(10);
    try
    {
        staticPowerIntf->estimatePower(validClock, validWorkload,
                                       validTemperature, minCores);
    }
    catch (const sdbusplus::xyz::openbmc_project::Common::Error::Unavailable&)
    {}

    staticPowerClockEffecter->unitIntf.reset();
    staticPowerTemperatureEffecter->unitIntf.reset();
    staticPowerWorkloadEffecter->unitIntf.reset();
    EXPECT_EQ(0, staticPowerIntf->maxCpuClockFrequency());
    EXPECT_EQ(0, staticPowerIntf->minCpuClockFrequency());
    EXPECT_EQ(0, staticPowerIntf->maxTemperature());
    EXPECT_EQ(0, staticPowerIntf->minTemperature());
    EXPECT_EQ(0, staticPowerIntf->maxWorkloadFactor());
    EXPECT_EQ(0, staticPowerIntf->minWorkloadFactor());

    EXPECT_NE(nullptr, remoteDebugNumericEffecter);
    EXPECT_NE(nullptr, staticPowerTemperatureEffecter);
    EXPECT_NE(nullptr, staticPowerWorkloadEffecter);
    EXPECT_NE(nullptr, staticPowerClockEffecter);
}

TEST_F(TerminusTest, nvidiaStaticPowerHintFailureCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000166");
    Terminus terminus(0x66, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis66"};

    auto createNumericEffecter =
        [&](uint16_t effecterId, uint8_t baseUnit, uint8_t minValue,
            uint8_t maxValue, const std::string& effecterName) {
            auto pdr = makeNumericEffecterValuePdrStruct(effecterId);
            pdr->base_unit = baseUnit;
            pdr->min_settable.value_u8 = minValue;
            pdr->max_settable.value_u8 = maxValue;
            std::string name = effecterName;
            auto effecter = std::make_shared<NumericEffecter>(
                terminus.getTid(), false, pdr, name, associationPath,
                terminusManager);
            terminus.numericEffecters.emplace_back(effecter);
            return effecter;
        };

    auto staticPowerTemperatureEffecter = createNumericEffecter(
        0x760, PLDM_SENSOR_UNIT_DEGRESS_C, 10, 80, "static_power_temp_fail");
    auto staticPowerWorkloadEffecter = createNumericEffecter(
        0x761, PLDM_SENSOR_UNIT_NONE, 1, 100, "static_power_workload_fail");
    auto staticPowerClockEffecter = createNumericEffecter(
        0x762, PLDM_SENSOR_UNIT_HERTZ, 20, 200, "static_power_clock_fail");
    auto staticPowerPowerEffecter = createNumericEffecter(
        0x763, PLDM_SENSOR_UNIT_WATTS, 5, 250, "static_power_power_fail");

    nvidia::nvidiaInitTerminus(terminus);

    ASSERT_EQ(1u, staticPowerPowerEffecter->oemIntfs.size());
    auto staticPowerIntf = std::dynamic_pointer_cast<OemStaticPowerHintInft>(
        staticPowerPowerEffecter->oemIntfs[0]);
    ASSERT_NE(nullptr, staticPowerIntf);

    const auto maxClock = staticPowerIntf->maxCpuClockFrequency();
    const auto minClock = staticPowerIntf->minCpuClockFrequency();
    const auto maxWorkload = staticPowerIntf->maxWorkloadFactor();
    const auto minWorkload = staticPowerIntf->minWorkloadFactor();
    const auto maxTemperature = staticPowerIntf->maxTemperature();
    const auto minTemperature = staticPowerIntf->minTemperature();
    const auto minCores = staticPowerIntf->minNumberOfCores();

    const double validClock = (maxClock + minClock) / 2.0;
    const double validWorkload = (maxWorkload + minWorkload) / 2.0;
    const double validTemperature = (maxTemperature + minTemperature) / 2.0;

    EXPECT_THROW(
        staticPowerIntf->estimatePower(minClock - 1, validWorkload,
                                       validTemperature, minCores),
        sdbusplus::xyz::openbmc_project::Common::Error::InvalidArgument);
    EXPECT_THROW(
        staticPowerIntf->estimatePower(validClock, minWorkload - 1,
                                       validTemperature, minCores),
        sdbusplus::xyz::openbmc_project::Common::Error::InvalidArgument);
    EXPECT_THROW(
        staticPowerIntf->estimatePower(validClock, validWorkload,
                                       minTemperature - 1, minCores),
        sdbusplus::xyz::openbmc_project::Common::Error::InvalidArgument);

    auto runFailureEstimate = [&](std::vector<std::vector<uint8_t>> responses) {
        ASSERT_EQ(PLDM_SUCCESS, terminusManager.clearQueuedResponses());
        for (auto response : responses)
        {
            ASSERT_EQ(PLDM_SUCCESS, terminusManager.enqueueResponse(response));
        }
        EXPECT_NO_THROW(staticPowerIntf->estimatePower(
            validClock, validWorkload, validTemperature, minCores));
        runEventLoopForMilliseconds(10);
    };

    runFailureEstimate({makeSetNumericEffecterValueResp(PLDM_ERROR),
                        makeGetNumericEffecterValueResp(
                            PLDM_EFFECTER_DATA_SIZE_UINT8,
                            EFFECTER_OPER_STATE_ENABLED_NOUPDATEPENDING)});

    runFailureEstimate(
        {makeSetNumericEffecterValueResp(),
         makeGetNumericEffecterValueResp(
             PLDM_EFFECTER_DATA_SIZE_UINT8,
             EFFECTER_OPER_STATE_ENABLED_NOUPDATEPENDING),
         makeSetNumericEffecterValueResp(PLDM_ERROR),
         makeGetNumericEffecterValueResp(
             PLDM_EFFECTER_DATA_SIZE_UINT8,
             EFFECTER_OPER_STATE_ENABLED_NOUPDATEPENDING)});

    runFailureEstimate(
        {makeSetNumericEffecterValueResp(),
         makeGetNumericEffecterValueResp(
             PLDM_EFFECTER_DATA_SIZE_UINT8,
             EFFECTER_OPER_STATE_ENABLED_NOUPDATEPENDING),
         makeSetNumericEffecterValueResp(),
         makeGetNumericEffecterValueResp(
             PLDM_EFFECTER_DATA_SIZE_UINT8,
             EFFECTER_OPER_STATE_ENABLED_NOUPDATEPENDING),
         makeSetNumericEffecterValueResp(PLDM_ERROR),
         makeGetNumericEffecterValueResp(
             PLDM_EFFECTER_DATA_SIZE_UINT8,
             EFFECTER_OPER_STATE_ENABLED_NOUPDATEPENDING)});

    runFailureEstimate(
        {makeSetNumericEffecterValueResp(),
         makeGetNumericEffecterValueResp(
             PLDM_EFFECTER_DATA_SIZE_UINT8,
             EFFECTER_OPER_STATE_ENABLED_NOUPDATEPENDING),
         makeSetNumericEffecterValueResp(),
         makeGetNumericEffecterValueResp(
             PLDM_EFFECTER_DATA_SIZE_UINT8,
             EFFECTER_OPER_STATE_ENABLED_NOUPDATEPENDING),
         makeSetNumericEffecterValueResp(),
         makeGetNumericEffecterValueResp(
             PLDM_EFFECTER_DATA_SIZE_UINT8,
             EFFECTER_OPER_STATE_ENABLED_NOUPDATEPENDING),
         makeGetNumericEffecterValueResp(
             PLDM_EFFECTER_DATA_SIZE_UINT8,
             EFFECTER_OPER_STATE_ENABLED_NOUPDATEPENDING, PLDM_ERROR)});
}

TEST_F(TerminusTest, nvidiaRemoteDebugMissingStateEffecterCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000167");
    Terminus terminus(0x67, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis67"};

    auto debugSensorInfo = makeDebugStateSetInfo(PLDM_ENTITY_SYS_BOARD, 6);
    auto debugStateSensor = std::make_shared<StateSensor>(
        terminus.getTid(), false, 0x770, debugSensorInfo, nullptr,
        associationPath, nullptr);
    terminus.stateSensors.emplace_back(debugStateSensor);

    auto remoteDebugTimeoutPdr = makeNumericEffecterValuePdrStruct(0x771);
    remoteDebugTimeoutPdr->base_unit = PLDM_SENSOR_UNIT_MINUTES;
    std::string effecterName{"remote_debug_timeout_missing_state_effecter"};
    auto remoteDebugNumericEffecter = std::make_shared<NumericEffecter>(
        terminus.getTid(), false, remoteDebugTimeoutPdr, effecterName,
        associationPath, terminusManager);
    terminus.numericEffecters.emplace_back(remoteDebugNumericEffecter);

    nvidia::nvidiaInitTerminus(terminus);

    EXPECT_TRUE(remoteDebugNumericEffecter->oemIntfs.empty());
}

TEST_F(TerminusTest, nvidiaRemoteDebugMissingNumericEffecterCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000168");
    Terminus terminus(0x68, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis68"};

    auto debugEffecterInfo = makeDebugStateSetInfo(PLDM_ENTITY_SYS_BOARD, 6);
    auto debugSensorInfo = makeDebugStateSetInfo(PLDM_ENTITY_SYS_BOARD, 6);
    auto debugStateEffecter = std::make_shared<StateEffecter>(
        terminus.getTid(), false, 0x772, debugEffecterInfo, nullptr,
        associationPath, terminusManager);
    auto debugStateSensor = std::make_shared<StateSensor>(
        terminus.getTid(), false, 0x773, debugSensorInfo, nullptr,
        associationPath, nullptr);
    terminus.stateEffecters.emplace_back(debugStateEffecter);
    terminus.stateSensors.emplace_back(debugStateSensor);

    nvidia::nvidiaInitTerminus(terminus);

    EXPECT_TRUE(debugStateEffecter->oemIntfs.empty());
}

TEST_F(TerminusTest, nvidiaRemoteDebugMissingStateSensorCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000169");
    Terminus terminus(0x69, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis69"};

    auto debugEffecterInfo = makeDebugStateSetInfo(PLDM_ENTITY_SYS_BOARD, 6);
    auto debugStateEffecter = std::make_shared<StateEffecter>(
        terminus.getTid(), false, 0x774, debugEffecterInfo, nullptr,
        associationPath, terminusManager);
    terminus.stateEffecters.emplace_back(debugStateEffecter);

    auto remoteDebugTimeoutPdr = makeNumericEffecterValuePdrStruct(0x775);
    remoteDebugTimeoutPdr->base_unit = PLDM_SENSOR_UNIT_MINUTES;
    std::string effecterName{"remote_debug_timeout_missing_state_sensor"};
    auto remoteDebugNumericEffecter = std::make_shared<NumericEffecter>(
        terminus.getTid(), false, remoteDebugTimeoutPdr, effecterName,
        associationPath, terminusManager);
    terminus.numericEffecters.emplace_back(remoteDebugNumericEffecter);

    nvidia::nvidiaInitTerminus(terminus);

    EXPECT_TRUE(debugStateEffecter->oemIntfs.empty());
}

TEST_F(TerminusTest, nvidiaRemoteDebugScanSkipsNonMatchingEntriesCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000016A");
    Terminus terminus(0x6A, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis6A"};

    auto unrelatedInfo = makeSingleStateSetInfo(PLDM_ENTITY_SYS_BOARD,
                                                PLDM_STATESET_ID_BOOT_REQUEST);
    auto unrelatedStateEffecter = std::make_shared<StateEffecter>(
        terminus.getTid(), false, 0x776, unrelatedInfo, nullptr,
        associationPath, terminusManager);
    terminus.stateEffecters.emplace_back(unrelatedStateEffecter);

    auto debugEffecterInfo = makeDebugStateSetInfo(PLDM_ENTITY_SYS_BOARD, 6);
    auto debugSensorInfo = makeDebugStateSetInfo(PLDM_ENTITY_SYS_BOARD, 6);
    auto debugStateEffecter = std::make_shared<StateEffecter>(
        terminus.getTid(), false, 0x777, debugEffecterInfo, nullptr,
        associationPath, terminusManager);
    auto unrelatedStateSensor = std::make_shared<StateSensor>(
        terminus.getTid(), false, 0x778, unrelatedInfo, nullptr,
        associationPath, nullptr);
    auto debugStateSensor = std::make_shared<StateSensor>(
        terminus.getTid(), false, 0x779, debugSensorInfo, nullptr,
        associationPath, nullptr);
    terminus.stateEffecters.emplace_back(debugStateEffecter);
    terminus.stateSensors.emplace_back(unrelatedStateSensor);
    terminus.stateSensors.emplace_back(debugStateSensor);

    auto createNumericEffecter =
        [&](uint16_t effecterId, uint8_t baseUnit, const std::string& name) {
            auto pdr = makeNumericEffecterValuePdrStruct(effecterId);
            pdr->base_unit = baseUnit;
            pdr->min_settable.value_u8 = 1;
            pdr->max_settable.value_u8 = 100;
            std::string effecterName = name;
            auto effecter = std::make_shared<NumericEffecter>(
                terminus.getTid(), false, pdr, effecterName, associationPath,
                terminusManager);
            terminus.numericEffecters.emplace_back(effecter);
            return effecter;
        };

    auto unrelatedNumeric = createNumericEffecter(0x77A, PLDM_SENSOR_UNIT_NONE,
                                                  "unrelated_numeric");
    auto remoteDebugTimeout = createNumericEffecter(
        0x77B, PLDM_SENSOR_UNIT_MINUTES, "remote_debug_timeout_scan");
    auto staticPowerPower = createNumericEffecter(0x77C, PLDM_SENSOR_UNIT_WATTS,
                                                  "static_power_power_scan");
    auto staticPowerWorkload = createNumericEffecter(
        0x77D, PLDM_SENSOR_UNIT_NONE, "static_power_workload_scan");
    auto staticPowerTemp = createNumericEffecter(
        0x77E, PLDM_SENSOR_UNIT_DEGRESS_C, "static_power_temp_scan");
    auto staticPowerClock = createNumericEffecter(0x77F, PLDM_SENSOR_UNIT_HERTZ,
                                                  "static_power_clock_scan");

    nvidia::nvidiaInitTerminus(terminus);

    EXPECT_TRUE(unrelatedStateEffecter->oemIntfs.empty());
    EXPECT_TRUE(unrelatedStateSensor->stateSets.empty() ||
                unrelatedStateSensor->stateSets[0] != nullptr);
    EXPECT_TRUE(unrelatedNumeric->oemIntfs.empty());
    ASSERT_EQ(1u, debugStateEffecter->oemIntfs.size());
    EXPECT_NE(nullptr, dynamic_cast<oem_nvidia::OemRemoteDebugIntf*>(
                           debugStateEffecter->oemIntfs[0].get()));
    ASSERT_EQ(1u, staticPowerPower->oemIntfs.size());
    EXPECT_NE(nullptr, std::dynamic_pointer_cast<OemStaticPowerHintInft>(
                           staticPowerPower->oemIntfs[0]));
    EXPECT_TRUE(remoteDebugTimeout->oemIntfs.empty());
    EXPECT_TRUE(staticPowerWorkload->oemIntfs.empty());
    EXPECT_TRUE(staticPowerTemp->oemIntfs.empty());
    EXPECT_TRUE(staticPowerClock->oemIntfs.empty());
}

TEST_F(TerminusTest, nvidiaRemoteDebugUsesFirstMatchingStateEntriesCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000016C");
    Terminus terminus(0x6C, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis6C"};

    auto debugEffecterInfo = makeDebugStateSetInfo(PLDM_ENTITY_SYS_BOARD, 6);
    auto debugSensorInfo = makeDebugStateSetInfo(PLDM_ENTITY_SYS_BOARD, 6);
    auto firstStateEffecter = std::make_shared<StateEffecter>(
        terminus.getTid(), false, 0x784, debugEffecterInfo, nullptr,
        associationPath, terminusManager);
    auto secondStateEffecter = std::make_shared<StateEffecter>(
        terminus.getTid(), false, 0x785, debugEffecterInfo, nullptr,
        associationPath, terminusManager);
    auto firstStateSensor = std::make_shared<StateSensor>(
        terminus.getTid(), false, 0x786, debugSensorInfo, nullptr,
        associationPath, nullptr);
    auto secondStateSensor = std::make_shared<StateSensor>(
        terminus.getTid(), false, 0x787, debugSensorInfo, nullptr,
        associationPath, nullptr);
    terminus.stateEffecters.emplace_back(firstStateEffecter);
    terminus.stateEffecters.emplace_back(secondStateEffecter);
    terminus.stateSensors.emplace_back(firstStateSensor);
    terminus.stateSensors.emplace_back(secondStateSensor);

    auto remoteDebugTimeoutPdr = makeNumericEffecterValuePdrStruct(0x788);
    remoteDebugTimeoutPdr->base_unit = PLDM_SENSOR_UNIT_MINUTES;
    remoteDebugTimeoutPdr->min_settable.value_u8 = 1;
    remoteDebugTimeoutPdr->max_settable.value_u8 = 60;
    std::string effecterName{"remote_debug_timeout_first_match"};
    auto remoteDebugNumericEffecter = std::make_shared<NumericEffecter>(
        terminus.getTid(), false, remoteDebugTimeoutPdr, effecterName,
        associationPath, terminusManager);
    terminus.numericEffecters.emplace_back(remoteDebugNumericEffecter);

    nvidia::nvidiaInitTerminus(terminus);

    ASSERT_EQ(1u, firstStateEffecter->oemIntfs.size());
    EXPECT_TRUE(secondStateEffecter->oemIntfs.empty());
    EXPECT_NE(nullptr, dynamic_cast<oem_nvidia::OemRemoteDebugIntf*>(
                           firstStateEffecter->oemIntfs[0].get()));
}

/* Parse a remote debug state effecter PDR and state sensor PDR as a device
 * sends them, with a remote debug timeout effecter. parsePDRs() builds the
 * effecter and sensor and runs nvidiaInitTerminus(). */
class RemoteDebugPdrTest : public TerminusTest
{
  protected:
    static constexpr uint16_t effecterId = 0x7A0;
    static constexpr uint16_t sensorId = 0x7A1;
    static constexpr uint16_t timeoutEffecterId = 0x7A2;

    RemoteDebugPdrTest() :
        terminus(0xD0, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                 terminusManager)
    {
        systemInventoryPath() =
            "/xyz/openbmc_project/inventory/system/chassis/chassisD0";
    }

    void addTimeoutEffecter()
    {
        const std::shared_ptr<pldm_numeric_effecter_value_pdr> timeoutPdr =
            makeNumericEffecterValuePdrStruct(timeoutEffecterId);
        timeoutPdr->base_unit = PLDM_SENSOR_UNIT_MINUTES;
        const std::string timeoutName{"remote_debug_timeout_pdr"};
        terminus.numericEffecters.emplace_back(
            std::make_shared<NumericEffecter>(
                terminus.getTid(), false, timeoutPdr, timeoutName,
                systemInventoryPath(), terminusManager));
    }

    void parse(const std::vector<uint16_t>& effecterStateSetIds,
               const std::vector<uint16_t>& sensorStateSetIds)
    {
        addTimeoutEffecter();
        terminus.pdrs.emplace_back(makeCompositeStatePdr(
            PLDM_STATE_EFFECTER_PDR, effecterId, effecterStateSetIds));
        terminus.pdrs.emplace_back(makeCompositeStatePdr(
            PLDM_STATE_SENSOR_PDR, sensorId, sensorStateSetIds));
        ASSERT_TRUE(terminus.parsePDRs());
        ASSERT_EQ(1u, terminus.stateEffecters.size());
        ASSERT_EQ(1u, terminus.stateSensors.size());
    }

    std::string uuid{"00000000-0000-0000-0000-0000000001D0"};
    Terminus terminus;
};

TEST_F(RemoteDebugPdrTest, createsInterfaceForDebugStateSets)
{
    ASSERT_NO_FATAL_FAILURE(parse(debugStateSetIds(), debugStateSetIds()));

    const std::shared_ptr<StateEffecter>& effecter = terminus.stateEffecters[0];
    ASSERT_EQ(1u, effecter->oemIntfs.size());
    EXPECT_NE(nullptr, dynamic_cast<oem_nvidia::OemRemoteDebugIntf*>(
                           effecter->oemIntfs[0].get()));
}

TEST_F(RemoteDebugPdrTest, rejectsEffecterWithUnsupportedStateSets)
{
    ASSERT_NO_FATAL_FAILURE(parse(
        debugThenOtherStateSetIds(unsupportedStateSetId), debugStateSetIds()));

    // The effecter drops the unsupported state sets, so it has fewer state
    // sets than debug components.
    const std::shared_ptr<StateEffecter>& effecter = terminus.stateEffecters[0];
    EXPECT_EQ(1u, effecter->stateSets.size());
    EXPECT_TRUE(effecter->oemIntfs.empty());
}

TEST_F(RemoteDebugPdrTest, rejectsEffecterWithLeadingUnsupportedStateSet)
{
    // An unsupported state set, then the six debug state sets.
    std::vector<uint16_t> effecterStateSetIds = debugStateSetIds();
    effecterStateSetIds.insert(effecterStateSetIds.begin(),
                               unsupportedStateSetId);
    ASSERT_NO_FATAL_FAILURE(parse(effecterStateSetIds, debugStateSetIds()));

    // The effecter drops the unsupported state set and builds six debug
    // state sets, one composite index off from the device's.
    const std::shared_ptr<StateEffecter>& effecter = terminus.stateEffecters[0];
    const std::vector<StateSetData>& declaredStateSets =
        std::get<std::vector<StateSetData>>(effecter->effecterInfo);
    EXPECT_EQ(7u, declaredStateSets.size());
    EXPECT_EQ(oem_nvidia::OemRemoteDebugIntf::debugCompCount,
              effecter->stateSets.size());
    EXPECT_TRUE(effecter->oemIntfs.empty());
}

TEST_F(RemoteDebugPdrTest, rejectsSensorWithUnsupportedStateSets)
{
    ASSERT_NO_FATAL_FAILURE(parse(
        debugStateSetIds(), debugThenOtherStateSetIds(unsupportedStateSetId)));

    // The sensor keeps a nullptr for each unsupported state set.
    const std::shared_ptr<StateSensor>& sensor = terminus.stateSensors[0];
    ASSERT_EQ(oem_nvidia::OemRemoteDebugIntf::debugCompCount,
              sensor->stateSets.size());
    EXPECT_NE(nullptr, sensor->stateSets[0]);
    EXPECT_EQ(nullptr, sensor->stateSets[1]);
    EXPECT_TRUE(terminus.stateEffecters[0]->oemIntfs.empty());
}

TEST_F(RemoteDebugPdrTest, rejectsEffecterWithOtherStateSets)
{
    ASSERT_NO_FATAL_FAILURE(
        parse(debugThenOtherStateSetIds(PLDM_STATESET_ID_BOOT_REQUEST),
              debugStateSetIds()));

    // The effecter builds all six state sets, but only entry 0 is a debug
    // state set.
    const std::shared_ptr<StateEffecter>& effecter = terminus.stateEffecters[0];
    EXPECT_EQ(oem_nvidia::OemRemoteDebugIntf::debugCompCount,
              effecter->stateSets.size());
    EXPECT_TRUE(effecter->oemIntfs.empty());
}

TEST_F(RemoteDebugPdrTest, rejectsSensorWithOtherStateSets)
{
    ASSERT_NO_FATAL_FAILURE(
        parse(debugStateSetIds(),
              debugThenOtherStateSetIds(PLDM_STATESET_ID_HEALTHSTATE)));

    // The sensor builds all six state sets, but only entry 0 is a debug
    // state set.
    const std::shared_ptr<StateSensor>& sensor = terminus.stateSensors[0];
    ASSERT_EQ(oem_nvidia::OemRemoteDebugIntf::debugCompCount,
              sensor->stateSets.size());
    EXPECT_NE(nullptr, sensor->stateSets[1]);
    EXPECT_TRUE(terminus.stateEffecters[0]->oemIntfs.empty());
}

/* An effecter that declares six state sets, the first one the debug state
 * set, but builds only one, comes before a valid one. Check that
 * nvidiaInitTerminus() skips it and creates the interface on the valid one. */
TEST_F(RemoteDebugPdrTest, skipsMalformedEffecterBeforeValidOne)
{
    constexpr uint16_t malformedEffecterId = 0x7A3;
    addTimeoutEffecter();
    terminus.pdrs.emplace_back(makeCompositeStatePdr(
        PLDM_STATE_EFFECTER_PDR, malformedEffecterId,
        debugThenOtherStateSetIds(unsupportedStateSetId)));
    terminus.pdrs.emplace_back(makeCompositeStatePdr(
        PLDM_STATE_EFFECTER_PDR, effecterId, debugStateSetIds()));
    terminus.pdrs.emplace_back(makeCompositeStatePdr(
        PLDM_STATE_SENSOR_PDR, sensorId, debugStateSetIds()));
    ASSERT_TRUE(terminus.parsePDRs());
    ASSERT_EQ(2u, terminus.stateEffecters.size());

    const std::shared_ptr<StateEffecter>& malformedEffecter =
        terminus.stateEffecters[0];
    const std::shared_ptr<StateEffecter>& validEffecter =
        terminus.stateEffecters[1];
    ASSERT_EQ(malformedEffecterId, malformedEffecter->effecterId);
    ASSERT_EQ(effecterId, validEffecter->effecterId);
    EXPECT_TRUE(malformedEffecter->oemIntfs.empty());
    ASSERT_EQ(1u, validEffecter->oemIntfs.size());
    EXPECT_NE(nullptr, dynamic_cast<oem_nvidia::OemRemoteDebugIntf*>(
                           validEffecter->oemIntfs[0].get()));
}

/* nvidiaInitTerminus() does not create the interface for such state sets.
 * Check that the interface itself does not index past the effecter's
 * state sets or dereference the sensor's null state sets. */
TEST_F(TerminusTest, remoteDebugIntfHandlesMissingStateSets)
{
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassisD1"};
    constexpr uint8_t tid = 0xD1;

    // A debug state set at entry 0 and unsupported state sets after it.
    StateSetInfo debugThenUnsupportedInfo =
        makeDebugStateSetInfo(PLDM_ENTITY_SYS_BOARD);
    std::vector<StateSetData>& debugThenUnsupported =
        std::get<std::vector<StateSetData>>(debugThenUnsupportedInfo);
    for (StateSetData& stateSetData :
         debugThenUnsupported | std::views::drop(1))
    {
        std::get<StateSetId>(stateSetData) = unsupportedStateSetId;
    }

    // An effecter with only the first state set, and one with all debug
    // state sets.
    const auto shortEffecter = std::make_shared<StateEffecter>(
        tid, false, 0x7B0, debugThenUnsupportedInfo, nullptr, associationPath,
        terminusManager);
    ASSERT_EQ(1u, shortEffecter->stateSets.size());

    const StateSetInfo debugInfo = makeDebugStateSetInfo(PLDM_ENTITY_SYS_BOARD);
    const auto debugEffecter =
        std::make_shared<StateEffecter>(tid, false, 0x7B1, debugInfo, nullptr,
                                        associationPath, terminusManager);
    for (const std::shared_ptr<StateEffecter>& effecter :
         {shortEffecter, debugEffecter})
    {
        for (const std::shared_ptr<StateSet>& stateSet : effecter->stateSets)
        {
            stateSet->setOpState(EFFECTER_OPER_STATE_ENABLED_NOUPDATEPENDING);
        }
    }

    // A sensor with null state sets after entry 0, and one with all debug
    // state sets.
    const auto nullSensor = std::make_shared<StateSensor>(
        tid, false, 0x7B2, debugThenUnsupportedInfo, nullptr, associationPath,
        nullptr);
    ASSERT_EQ(nullptr, nullSensor->stateSets[1]);

    const auto debugSensor = std::make_shared<StateSensor>(
        tid, false, 0x7B3, debugInfo, nullptr, associationPath, nullptr);
    for (const std::shared_ptr<StateSet>& stateSet : debugSensor->stateSets)
    {
        stateSet->setValue(PLDM_STATE_SET_DEBUG_STATE_ENABLED);
    }

    const std::shared_ptr<pldm_numeric_effecter_value_pdr> timeoutPdr =
        makeNumericEffecterValuePdrStruct(0x7B4);
    timeoutPdr->base_unit = PLDM_SENSOR_UNIT_MINUTES;
    const std::string timeoutName{"remote_debug_timeout_missing"};
    const auto timeoutEffecter = std::make_shared<NumericEffecter>(
        tid, false, timeoutPdr, timeoutName, associationPath, terminusManager);

    // The effecter has a state set only for the first debug component.
    oem_nvidia::OemRemoteDebugIntf shortEffecterStates(
        bus, shortEffecter->path.c_str(), shortEffecter, timeoutEffecter,
        debugSensor);
    EXPECT_EQ(oem_nvidia::DebugState::Enabled, shortEffecterStates.jtagDebug());
    EXPECT_EQ(oem_nvidia::DebugState::Unknown,
              shortEffecterStates.deviceDebug());
    EXPECT_EQ(oem_nvidia::DebugState::Unknown,
              shortEffecterStates.invasiveDebug());
    EXPECT_THROW(
        shortEffecterStates.enable({oem_nvidia::DebugPolicy::DeviceDebug}),
        sdbusplus::xyz::openbmc_project::Common::Error::NotAllowed);
    EXPECT_THROW(
        shortEffecterStates.disable({oem_nvidia::DebugPolicy::InvasiveDebug}),
        sdbusplus::xyz::openbmc_project::Common::Error::NotAllowed);

    // The sensor has a state set only for the first debug component.
    oem_nvidia::OemRemoteDebugIntf nullSensorStates(
        bus, debugEffecter->path.c_str(), debugEffecter, timeoutEffecter,
        nullSensor);
    EXPECT_EQ(oem_nvidia::DebugState::Offline, nullSensorStates.jtagDebug());
    EXPECT_EQ(oem_nvidia::DebugState::Unknown, nullSensorStates.deviceDebug());
    EXPECT_EQ(oem_nvidia::DebugState::Unknown,
              nullSensorStates.invasiveDebug());
    EXPECT_THROW(
        nullSensorStates.enable({oem_nvidia::DebugPolicy::DeviceDebug}),
        sdbusplus::xyz::openbmc_project::Common::Error::NotAllowed);
    EXPECT_THROW(
        nullSensorStates.disable({oem_nvidia::DebugPolicy::InvasiveDebug}),
        sdbusplus::xyz::openbmc_project::Common::Error::NotAllowed);

    // A missing state set reads as Unknown, even while the effecter has an
    // update pending.
    debugEffecter->stateSets[1]->setOpState(
        EFFECTER_OPER_STATE_ENABLED_UPDATEPENDING);
    EXPECT_EQ(oem_nvidia::DebugState::Unknown, nullSensorStates.deviceDebug());

    // One missing component rejects the whole request, even when the other
    // component could be set.
    nullSensor->stateSets[0]->setValue(PLDM_STATE_SET_DEBUG_STATE_ENABLED);
    ASSERT_EQ(oem_nvidia::DebugState::Enabled, nullSensorStates.jtagDebug());
    EXPECT_THROW(nullSensorStates.enable(
                     {oem_nvidia::DebugPolicy::JtagDebug,
                      oem_nvidia::DebugPolicy::DeviceDebug}),
                 sdbusplus::xyz::openbmc_project::Common::Error::NotAllowed);
}

TEST_F(TerminusTest, nvidiaInitTerminusMatchesLaterAssociatedEffectersCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000016B");
    Terminus terminus(0x6B, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis6B"};

    auto unrelatedNumericPdr = makeNumericEffecterValuePdrStruct(0x780);
    auto matchedNumericPdr = makeNumericEffecterValuePdrStruct(0x781);
    std::string unrelatedNumericName{"oem_numeric_effecter_unrelated"};
    std::string matchedNumericName{"oem_numeric_effecter_matched"};
    auto unrelatedNumeric = std::make_shared<NumericEffecter>(
        terminus.getTid(), false, unrelatedNumericPdr, unrelatedNumericName,
        associationPath, terminusManager);
    auto matchedNumeric = std::make_shared<NumericEffecter>(
        terminus.getTid(), false, matchedNumericPdr, matchedNumericName,
        associationPath, terminusManager);
    terminus.numericEffecters.emplace_back(unrelatedNumeric);
    terminus.numericEffecters.emplace_back(matchedNumeric);

    auto unrelatedStateInfo = makeSingleStateSetInfo(
        PLDM_ENTITY_SYS_BOARD, PLDM_STATESET_ID_BOOT_REQUEST);
    auto matchedStateInfo = makeSingleStateSetInfo(
        PLDM_ENTITY_SYS_BOARD, PLDM_STATESET_ID_BOOT_REQUEST);
    auto unrelatedState = std::make_shared<StateEffecter>(
        terminus.getTid(), false, 0x782, unrelatedStateInfo, nullptr,
        associationPath, terminusManager);
    auto matchedState = std::make_shared<StateEffecter>(
        terminus.getTid(), false, 0x783, matchedStateInfo, nullptr,
        associationPath, terminusManager);
    terminus.stateEffecters.emplace_back(unrelatedState);
    terminus.stateEffecters.emplace_back(matchedState);

    nvidia::nvidia_oem_effecter_powercap_pdr powerCapPdr{};
    powerCapPdr.terminus_handle = 1;
    powerCapPdr.oem_pdr_type = static_cast<uint8_t>(
        nvidia::NvidiaOemPdrType::NVIDIA_OEM_PDR_TYPE_EFFECTER_POWERCAP);
    powerCapPdr.oem_effecter_powercap = static_cast<uint8_t>(
        nvidia::OemPowerCapPersistence::OEM_POWERCAP_EDPP_NONVOLATILE);
    powerCapPdr.associated_effecterid = 0x781;

    nvidia::nvidia_oem_effecter_storage_pdr storagePdr{};
    storagePdr.terminus_handle = 1;
    storagePdr.oem_pdr_type = static_cast<uint8_t>(
        nvidia::NvidiaOemPdrType::NVIDIA_OEM_PDR_TYPE_EFFECTER_STORAGE);
    storagePdr.oem_effecter_storage = static_cast<uint8_t>(
        nvidia::OemStorageSecureState::OEM_STORAGE_SECURE_VARIABLE);
    storagePdr.associated_effecterid = 0x783;

    terminus.oemPdrs.emplace_back(nvidia::NvidiaIana,
                                  static_cast<OemRecordId>(0x781),
                                  structToBytes(powerCapPdr));
    terminus.oemPdrs.emplace_back(nvidia::NvidiaIana,
                                  static_cast<OemRecordId>(0x783),
                                  structToBytes(storagePdr));

    nvidia::nvidiaInitTerminus(terminus);

    EXPECT_TRUE(unrelatedNumeric->oemIntfs.empty());
    ASSERT_EQ(1u, matchedNumeric->oemIntfs.size());
    auto persistenceIntf =
        std::dynamic_pointer_cast<nvidia::OemPersistenceIntf>(
            matchedNumeric->oemIntfs[0]);
    ASSERT_NE(nullptr, persistenceIntf);
    EXPECT_TRUE(persistenceIntf->persistent());

    EXPECT_TRUE(unrelatedState->oemIntfs.empty());
    ASSERT_EQ(1u, matchedState->oemIntfs.size());
    auto* storageIntf =
        dynamic_cast<nvidia::OemStorageIntf*>(matchedState->oemIntfs[0].get());
    ASSERT_NE(nullptr, storageIntf);
    EXPECT_TRUE(storageIntf->secure());
}

TEST_F(TerminusTest, nvidiaStaticPowerHintPowerOnlyCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000170");
    Terminus terminus(0x70, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis70"};

    auto powerPdr = makeNumericEffecterValuePdrStruct(0x776);
    powerPdr->base_unit = PLDM_SENSOR_UNIT_WATTS;
    powerPdr->min_settable.value_u8 = 5;
    powerPdr->max_settable.value_u8 = 250;
    std::string powerName{"static_power_power_only"};
    auto powerEffecter = std::make_shared<NumericEffecter>(
        terminus.getTid(), false, powerPdr, powerName, associationPath,
        terminusManager);
    terminus.numericEffecters.emplace_back(powerEffecter);

    nvidia::nvidiaInitTerminus(terminus);

    EXPECT_TRUE(powerEffecter->oemIntfs.empty());
}

TEST_F(TerminusTest, nvidiaStaticPowerHintMissingPowerEstimationCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000171");
    Terminus terminus(0x71, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis71"};

    auto createNumericEffecter =
        [&](uint16_t effecterId, uint8_t baseUnit, uint8_t minValue,
            uint8_t maxValue, const std::string& effecterName) {
            auto pdr = makeNumericEffecterValuePdrStruct(effecterId);
            pdr->base_unit = baseUnit;
            pdr->min_settable.value_u8 = minValue;
            pdr->max_settable.value_u8 = maxValue;
            std::string name = effecterName;
            auto effecter = std::make_shared<NumericEffecter>(
                terminus.getTid(), false, pdr, name, associationPath,
                terminusManager);
            terminus.numericEffecters.emplace_back(effecter);
            return effecter;
        };

    auto staticPowerTemperatureEffecter =
        createNumericEffecter(0x777, PLDM_SENSOR_UNIT_DEGRESS_C, 10, 80,
                              "static_power_temp_missing_power");
    auto staticPowerWorkloadEffecter =
        createNumericEffecter(0x778, PLDM_SENSOR_UNIT_NONE, 1, 100,
                              "static_power_workload_missing_power");
    auto staticPowerClockEffecter =
        createNumericEffecter(0x779, PLDM_SENSOR_UNIT_HERTZ, 20, 200,
                              "static_power_clock_missing_power");

    nvidia::nvidiaInitTerminus(terminus);

    EXPECT_TRUE(staticPowerTemperatureEffecter->oemIntfs.empty());
    EXPECT_TRUE(staticPowerWorkloadEffecter->oemIntfs.empty());
    EXPECT_TRUE(staticPowerClockEffecter->oemIntfs.empty());
}

TEST_F(TerminusTest, nvidiaStaticPowerHintMissingTemperatureCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000172");
    Terminus terminus(0x72, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis72"};

    auto createNumericEffecter =
        [&](uint16_t effecterId, uint8_t baseUnit, const std::string& name) {
            auto pdr = makeNumericEffecterValuePdrStruct(effecterId);
            pdr->base_unit = baseUnit;
            pdr->min_settable.value_u8 = 1;
            pdr->max_settable.value_u8 = 100;
            std::string effecterName = name;
            auto effecter = std::make_shared<NumericEffecter>(
                terminus.getTid(), false, pdr, effecterName, associationPath,
                terminusManager);
            terminus.numericEffecters.emplace_back(effecter);
            return effecter;
        };

    auto workloadEffecter = createNumericEffecter(
        0x780, PLDM_SENSOR_UNIT_NONE, "static_power_workload_missing_temp");
    auto clockEffecter = createNumericEffecter(
        0x781, PLDM_SENSOR_UNIT_HERTZ, "static_power_clock_missing_temp");
    auto powerEffecter = createNumericEffecter(
        0x782, PLDM_SENSOR_UNIT_WATTS, "static_power_power_missing_temp");

    nvidia::nvidiaInitTerminus(terminus);

    EXPECT_TRUE(workloadEffecter->oemIntfs.empty());
    EXPECT_TRUE(clockEffecter->oemIntfs.empty());
    EXPECT_TRUE(powerEffecter->oemIntfs.empty());
}

TEST_F(TerminusTest, nvidiaStaticPowerHintMissingWorkloadCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000173");
    Terminus terminus(0x73, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis73"};

    auto createNumericEffecter =
        [&](uint16_t effecterId, uint8_t baseUnit, const std::string& name) {
            auto pdr = makeNumericEffecterValuePdrStruct(effecterId);
            pdr->base_unit = baseUnit;
            pdr->min_settable.value_u8 = 1;
            pdr->max_settable.value_u8 = 100;
            std::string effecterName = name;
            auto effecter = std::make_shared<NumericEffecter>(
                terminus.getTid(), false, pdr, effecterName, associationPath,
                terminusManager);
            terminus.numericEffecters.emplace_back(effecter);
            return effecter;
        };

    auto temperatureEffecter =
        createNumericEffecter(0x783, PLDM_SENSOR_UNIT_DEGRESS_C,
                              "static_power_temperature_missing_workload");
    auto clockEffecter = createNumericEffecter(
        0x784, PLDM_SENSOR_UNIT_HERTZ, "static_power_clock_missing_workload");
    auto powerEffecter = createNumericEffecter(
        0x785, PLDM_SENSOR_UNIT_WATTS, "static_power_power_missing_workload");

    nvidia::nvidiaInitTerminus(terminus);

    EXPECT_TRUE(temperatureEffecter->oemIntfs.empty());
    EXPECT_TRUE(clockEffecter->oemIntfs.empty());
    EXPECT_TRUE(powerEffecter->oemIntfs.empty());
}

TEST_F(TerminusTest, nvidiaStaticPowerHintMissingClockCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000174");
    Terminus terminus(0x74, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis74"};

    auto createNumericEffecter =
        [&](uint16_t effecterId, uint8_t baseUnit, const std::string& name) {
            auto pdr = makeNumericEffecterValuePdrStruct(effecterId);
            pdr->base_unit = baseUnit;
            pdr->min_settable.value_u8 = 1;
            pdr->max_settable.value_u8 = 100;
            std::string effecterName = name;
            auto effecter = std::make_shared<NumericEffecter>(
                terminus.getTid(), false, pdr, effecterName, associationPath,
                terminusManager);
            terminus.numericEffecters.emplace_back(effecter);
            return effecter;
        };

    auto temperatureEffecter =
        createNumericEffecter(0x786, PLDM_SENSOR_UNIT_DEGRESS_C,
                              "static_power_temperature_missing_clock");
    auto workloadEffecter = createNumericEffecter(
        0x787, PLDM_SENSOR_UNIT_NONE, "static_power_workload_missing_clock");
    auto powerEffecter = createNumericEffecter(
        0x788, PLDM_SENSOR_UNIT_WATTS, "static_power_power_missing_clock");

    nvidia::nvidiaInitTerminus(terminus);

    EXPECT_TRUE(temperatureEffecter->oemIntfs.empty());
    EXPECT_TRUE(workloadEffecter->oemIntfs.empty());
    EXPECT_TRUE(powerEffecter->oemIntfs.empty());
}

TEST_F(TerminusTest, nvidiaStaticPowerHintEstimateInProgressCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000172");
    Terminus terminus(0x72, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis72"};

    auto createNumericEffecter =
        [&](uint16_t effecterId, uint8_t baseUnit, uint8_t minValue,
            uint8_t maxValue, const std::string& effecterName) {
            auto pdr = makeNumericEffecterValuePdrStruct(effecterId);
            pdr->base_unit = baseUnit;
            pdr->min_settable.value_u8 = minValue;
            pdr->max_settable.value_u8 = maxValue;
            std::string name = effecterName;
            auto effecter = std::make_shared<NumericEffecter>(
                terminus.getTid(), false, pdr, name, associationPath,
                terminusManager);
            terminus.numericEffecters.emplace_back(effecter);
            return effecter;
        };

    createNumericEffecter(0x77A, PLDM_SENSOR_UNIT_DEGRESS_C, 10, 80,
                          "static_power_temp_progress");
    createNumericEffecter(0x77B, PLDM_SENSOR_UNIT_NONE, 1, 100,
                          "static_power_workload_progress");
    createNumericEffecter(0x77C, PLDM_SENSOR_UNIT_HERTZ, 20, 200,
                          "static_power_clock_progress");
    auto staticPowerPowerEffecter = createNumericEffecter(
        0x77D, PLDM_SENSOR_UNIT_WATTS, 5, 250, "static_power_power_progress");

    nvidia::nvidiaInitTerminus(terminus);

    ASSERT_EQ(1u, staticPowerPowerEffecter->oemIntfs.size());
    auto staticPowerIntf = std::dynamic_pointer_cast<OemStaticPowerHintInft>(
        staticPowerPowerEffecter->oemIntfs[0]);
    ASSERT_NE(nullptr, staticPowerIntf);

    staticPowerIntf->estimationTaskHandle.emplace();
    EXPECT_THROW(staticPowerIntf->estimatePower(
                     staticPowerIntf->minCpuClockFrequency(),
                     staticPowerIntf->minWorkloadFactor(),
                     staticPowerIntf->minTemperature(),
                     staticPowerIntf->minNumberOfCores()),
                 sdbusplus::xyz::openbmc_project::Common::Error::Unavailable);
    EXPECT_TRUE(staticPowerIntf->estimationTaskHandle.has_value());
    staticPowerIntf->estimationTaskHandle.reset();
}

TEST_F(TerminusTest, nvidiaInitTerminusRemoteDebugMatrixCoverage)
{
    auto makeRepeatedStateSetInfo = [](uint16_t stateSetId) {
        std::vector<StateSetData> stateSets;
        stateSets.reserve(6);
        for (size_t i = 0; i < 6; ++i)
        {
            stateSets.emplace_back(stateSetId,
                                   PossibleStates{0, 1, 2, 3, 4, 5, 6, 7});
        }
        return std::make_tuple(EntityInfo{1, PLDM_ENTITY_SYS_BOARD, 1},
                               stateSets);
    };

    {
        std::string uuid("00000000-0000-0000-0000-000000000173");
        Terminus terminus(0x73, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                          terminusManager);
        std::string associationPath{
            "/xyz/openbmc_project/inventory/system/chassis/chassis73"};

        auto nonDebugEffecterInfo =
            makeRepeatedStateSetInfo(PLDM_STATESET_ID_BOOT_REQUEST);
        auto debugEffecterInfo =
            makeDebugStateSetInfo(PLDM_ENTITY_SYS_BOARD, 6);
        auto nonDebugSensorInfo =
            makeRepeatedStateSetInfo(PLDM_STATESET_ID_BOOT_REQUEST);
        auto debugSensorInfo = makeDebugStateSetInfo(PLDM_ENTITY_SYS_BOARD, 6);

        auto nonDebugEffecter = std::make_shared<StateEffecter>(
            terminus.getTid(), false, 0x780, nonDebugEffecterInfo, nullptr,
            associationPath, terminusManager);
        auto debugEffecter = std::make_shared<StateEffecter>(
            terminus.getTid(), false, 0x781, debugEffecterInfo, nullptr,
            associationPath, terminusManager);
        auto nonDebugSensor = std::make_shared<StateSensor>(
            terminus.getTid(), false, 0x782, nonDebugSensorInfo, nullptr,
            associationPath, nullptr);
        auto debugSensor = std::make_shared<StateSensor>(
            terminus.getTid(), false, 0x783, debugSensorInfo, nullptr,
            associationPath, nullptr);
        auto timeoutPdr = makeNumericEffecterValuePdrStruct(0x784);
        timeoutPdr->base_unit = PLDM_SENSOR_UNIT_MINUTES;
        std::string timeoutName{"remote_debug_timeout_matrix"};
        auto timeoutEffecter = std::make_shared<NumericEffecter>(
            terminus.getTid(), false, timeoutPdr, timeoutName, associationPath,
            terminusManager);

        terminus.stateEffecters.emplace_back(nonDebugEffecter);
        terminus.stateEffecters.emplace_back(debugEffecter);
        terminus.stateSensors.emplace_back(nonDebugSensor);
        terminus.stateSensors.emplace_back(debugSensor);
        terminus.numericEffecters.emplace_back(timeoutEffecter);

        nvidia::nvidiaInitTerminus(terminus);

        EXPECT_TRUE(nonDebugEffecter->oemIntfs.empty());
        ASSERT_EQ(1u, debugEffecter->oemIntfs.size());
    }

    for (uint8_t mask = 0; mask < 8; ++mask)
    {
        std::string uuid("00000000-0000-0000-0000-000000000174");
        Terminus terminus(static_cast<uint8_t>(0x80 + mask),
                          1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                          terminusManager);
        std::string associationPath =
            "/xyz/openbmc_project/inventory/system/chassis/remote_debug_" +
            std::to_string(mask);

        std::shared_ptr<StateEffecter> debugEffecter;
        if (mask & 0x1)
        {
            auto debugEffecterInfo =
                makeDebugStateSetInfo(PLDM_ENTITY_SYS_BOARD, 6);
            debugEffecter = std::make_shared<StateEffecter>(
                terminus.getTid(), false, static_cast<uint16_t>(0x790 + mask),
                debugEffecterInfo, nullptr, associationPath, terminusManager);
            terminus.stateEffecters.emplace_back(debugEffecter);
        }

        if (mask & 0x2)
        {
            auto timeoutPdr = makeNumericEffecterValuePdrStruct(
                static_cast<uint16_t>(0x7A0 + mask));
            timeoutPdr->base_unit = PLDM_SENSOR_UNIT_MINUTES;
            std::string timeoutName =
                "remote_debug_timeout_" + std::to_string(mask);
            terminus.numericEffecters.emplace_back(
                std::make_shared<NumericEffecter>(
                    terminus.getTid(), false, timeoutPdr, timeoutName,
                    associationPath, terminusManager));
        }

        if (mask & 0x4)
        {
            auto debugSensorInfo =
                makeDebugStateSetInfo(PLDM_ENTITY_SYS_BOARD, 6);
            terminus.stateSensors.emplace_back(std::make_shared<StateSensor>(
                terminus.getTid(), false, static_cast<uint16_t>(0x7B0 + mask),
                debugSensorInfo, nullptr, associationPath, nullptr));
        }

        nvidia::nvidiaInitTerminus(terminus);

        if (debugEffecter)
        {
            EXPECT_EQ(mask == 0x7 ? 1u : 0u, debugEffecter->oemIntfs.size());
        }
    }
}

TEST_F(TerminusTest, nvidiaInitTerminusNumericEntityTypeGuardCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000175");
    Terminus terminus(0x90, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis90"};

    auto createNumericEffecter = [&](uint16_t effecterId, uint8_t baseUnit,
                                     const std::string& effecterName) {
        auto pdr =
            makeNumericEffecterValuePdrStruct(effecterId, PLDM_ENTITY_PROC, 1);
        pdr->base_unit = baseUnit;
        std::string name = effecterName;
        auto effecter = std::make_shared<NumericEffecter>(
            terminus.getTid(), false, pdr, name, associationPath,
            terminusManager);
        terminus.numericEffecters.emplace_back(effecter);
        return effecter;
    };

    auto remoteDebugTimeout = createNumericEffecter(
        0x7C0, PLDM_SENSOR_UNIT_MINUTES, "remote_debug_timeout_proc");
    auto staticPowerTemperature = createNumericEffecter(
        0x7C1, PLDM_SENSOR_UNIT_DEGRESS_C, "static_power_temp_proc");
    auto staticPowerClock = createNumericEffecter(0x7C2, PLDM_SENSOR_UNIT_HERTZ,
                                                  "static_power_clock_proc");

    nvidia::nvidiaInitTerminus(terminus);

    EXPECT_TRUE(remoteDebugTimeout->oemIntfs.empty());
    EXPECT_TRUE(staticPowerTemperature->oemIntfs.empty());
    EXPECT_TRUE(staticPowerClock->oemIntfs.empty());
}

TEST_F(TerminusTest, nvidiaInitTerminusStaticPowerMatrixCoverage)
{
    for (uint8_t mask = 0; mask < 16; ++mask)
    {
        std::string uuid("00000000-0000-0000-0000-000000000176");
        Terminus terminus(static_cast<uint8_t>(0xA0 + mask),
                          1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                          terminusManager);
        std::string associationPath =
            "/xyz/openbmc_project/inventory/system/chassis/static_power_" +
            std::to_string(mask);

        auto createNumericEffecter =
            [&](uint16_t effecterId, uint8_t baseUnit, uint8_t minValue,
                uint8_t maxValue, const std::string& effecterName) {
                auto pdr = makeNumericEffecterValuePdrStruct(effecterId);
                pdr->base_unit = baseUnit;
                pdr->min_settable.value_u8 = minValue;
                pdr->max_settable.value_u8 = maxValue;
                std::string name = effecterName;
                auto effecter = std::make_shared<NumericEffecter>(
                    terminus.getTid(), false, pdr, name, associationPath,
                    terminusManager);
                terminus.numericEffecters.emplace_back(effecter);
                return effecter;
            };

        std::shared_ptr<NumericEffecter> powerEffecter;
        std::shared_ptr<NumericEffecter> temperatureEffecter;
        std::shared_ptr<NumericEffecter> workloadEffecter;
        std::shared_ptr<NumericEffecter> clockEffecter;

        if (mask & 0x1)
        {
            temperatureEffecter = createNumericEffecter(
                static_cast<uint16_t>(0x7D0 + mask), PLDM_SENSOR_UNIT_DEGRESS_C,
                10, 80, "static_power_temp_" + std::to_string(mask));
        }
        if (mask & 0x2)
        {
            workloadEffecter = createNumericEffecter(
                static_cast<uint16_t>(0x7E0 + mask), PLDM_SENSOR_UNIT_NONE, 1,
                100, "static_power_workload_" + std::to_string(mask));
        }
        if (mask & 0x4)
        {
            clockEffecter = createNumericEffecter(
                static_cast<uint16_t>(0x7F0 + mask), PLDM_SENSOR_UNIT_HERTZ, 20,
                200, "static_power_clock_" + std::to_string(mask));
        }
        if (mask & 0x8)
        {
            powerEffecter = createNumericEffecter(
                static_cast<uint16_t>(0x800 + mask), PLDM_SENSOR_UNIT_WATTS, 5,
                250, "static_power_power_" + std::to_string(mask));
        }

        nvidia::nvidiaInitTerminus(terminus);

        if (powerEffecter)
        {
            EXPECT_EQ(mask == 0xF ? 1u : 0u, powerEffecter->oemIntfs.size());
        }
        if (mask != 0xF)
        {
            if (temperatureEffecter)
            {
                EXPECT_TRUE(temperatureEffecter->oemIntfs.empty());
            }
            if (workloadEffecter)
            {
                EXPECT_TRUE(workloadEffecter->oemIntfs.empty());
            }
            if (clockEffecter)
            {
                EXPECT_TRUE(clockEffecter->oemIntfs.empty());
            }
        }
    }
}

TEST_F(TerminusTest, nvidiaInitTerminusNonMatchingCandidatesCoverage)
{
    auto makeRepeatedStateSetInfo = [](uint16_t stateSetId) {
        std::vector<StateSetData> stateSets;
        stateSets.reserve(6);
        for (size_t i = 0; i < 6; ++i)
        {
            stateSets.emplace_back(stateSetId,
                                   PossibleStates{0, 1, 2, 3, 4, 5, 6, 7});
        }
        return std::make_tuple(EntityInfo{1, PLDM_ENTITY_SYS_BOARD, 1},
                               stateSets);
    };

    std::string uuid("00000000-0000-0000-0000-000000000177");
    Terminus terminus(0xB0, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassisB0"};

    auto nonDebugEffecterInfo =
        makeRepeatedStateSetInfo(PLDM_STATESET_ID_BOOT_REQUEST);
    auto nonDebugSensorInfo =
        makeRepeatedStateSetInfo(PLDM_STATESET_ID_BOOT_REQUEST);
    auto nonDebugEffecter = std::make_shared<StateEffecter>(
        terminus.getTid(), false, 0x810, nonDebugEffecterInfo, nullptr,
        associationPath, terminusManager);
    auto nonDebugSensor = std::make_shared<StateSensor>(
        terminus.getTid(), false, 0x811, nonDebugSensorInfo, nullptr,
        associationPath, nullptr);
    terminus.stateEffecters.emplace_back(nonDebugEffecter);
    terminus.stateSensors.emplace_back(nonDebugSensor);

    auto irrelevantPdr =
        makeNumericEffecterValuePdrStruct(0x812, PLDM_ENTITY_PROC, 1);
    irrelevantPdr->base_unit = PLDM_SENSOR_UNIT_MINUTES;
    std::string irrelevantName{"irrelevant_numeric_effecter"};
    auto irrelevantEffecter = std::make_shared<NumericEffecter>(
        terminus.getTid(), false, irrelevantPdr, irrelevantName,
        associationPath, terminusManager);
    terminus.numericEffecters.emplace_back(irrelevantEffecter);

    nvidia::nvidiaInitTerminus(terminus);

    EXPECT_TRUE(nonDebugEffecter->oemIntfs.empty());
    EXPECT_TRUE(irrelevantEffecter->oemIntfs.empty());
}

TEST_F(TerminusTest, nvidiaInitTerminusPrepopulatedOemInterfaceCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000178");
    Terminus terminus(0xB1, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassisB1"};

    auto powerCapEffecterPdr = makeNumericEffecterValuePdrStruct(0x820);
    std::string powerCapName{"power_cap_prepopulated"};
    auto powerCapEffecter = std::make_shared<NumericEffecter>(
        terminus.getTid(), false, powerCapEffecterPdr, powerCapName,
        associationPath, terminusManager);
    terminus.numericEffecters.emplace_back(powerCapEffecter);

    auto createNumericEffecter =
        [&](uint16_t effecterId, uint8_t baseUnit, uint8_t minValue,
            uint8_t maxValue, const std::string& effecterName) {
            auto pdr = makeNumericEffecterValuePdrStruct(effecterId);
            pdr->base_unit = baseUnit;
            pdr->min_settable.value_u8 = minValue;
            pdr->max_settable.value_u8 = maxValue;
            std::string name = effecterName;
            auto effecter = std::make_shared<NumericEffecter>(
                terminus.getTid(), false, pdr, name, associationPath,
                terminusManager);
            terminus.numericEffecters.emplace_back(effecter);
            return effecter;
        };

    createNumericEffecter(0x821, PLDM_SENSOR_UNIT_DEGRESS_C, 10, 80,
                          "static_power_temp_prepopulated");
    createNumericEffecter(0x822, PLDM_SENSOR_UNIT_NONE, 1, 100,
                          "static_power_workload_prepopulated");
    createNumericEffecter(0x823, PLDM_SENSOR_UNIT_HERTZ, 20, 200,
                          "static_power_clock_prepopulated");
    auto staticPowerPowerEffecter =
        createNumericEffecter(0x824, PLDM_SENSOR_UNIT_WATTS, 5, 250,
                              "static_power_power_prepopulated");

    nvidia::nvidia_oem_effecter_powercap_pdr powerCapPdr{};
    powerCapPdr.terminus_handle = 1;
    powerCapPdr.oem_pdr_type = static_cast<uint8_t>(
        nvidia::NvidiaOemPdrType::NVIDIA_OEM_PDR_TYPE_EFFECTER_POWERCAP);
    powerCapPdr.oem_effecter_powercap = static_cast<uint8_t>(
        nvidia::OemPowerCapPersistence::OEM_POWERCAP_TDP_NONVOLATILE);
    powerCapPdr.associated_effecterid = 0x820;
    terminus.oemPdrs.emplace_back(nvidia::NvidiaIana,
                                  static_cast<OemRecordId>(0x820),
                                  structToBytes(powerCapPdr));

    auto& bus = pldm::utils::DBusHandler::getBus();
    powerCapEffecter->oemIntfs.emplace_back(
        std::make_shared<nvidia::OemPersistenceIntf>(
            bus,
            "/xyz/openbmc_project/control/coverage/power_cap_preexisting"));
    staticPowerPowerEffecter->oemIntfs.emplace_back(
        std::make_shared<nvidia::OemPersistenceIntf>(
            bus,
            "/xyz/openbmc_project/control/coverage/static_power_preexisting"));

    nvidia::nvidiaInitTerminus(terminus);

    EXPECT_EQ(2u, powerCapEffecter->oemIntfs.size());
    EXPECT_EQ(2u, staticPowerPowerEffecter->oemIntfs.size());
}

TEST_F(TerminusTest, nvidiaStaticPowerHintCompletedHandleCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000179");
    Terminus terminus(0xB2, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassisB2"};

    auto createNumericEffecter =
        [&](uint16_t effecterId, uint8_t baseUnit, uint8_t minValue,
            uint8_t maxValue, const std::string& effecterName) {
            auto pdr = makeNumericEffecterValuePdrStruct(effecterId);
            pdr->base_unit = baseUnit;
            pdr->min_settable.value_u8 = minValue;
            pdr->max_settable.value_u8 = maxValue;
            std::string name = effecterName;
            auto effecter = std::make_shared<NumericEffecter>(
                terminus.getTid(), false, pdr, name, associationPath,
                terminusManager);
            terminus.numericEffecters.emplace_back(effecter);
            return effecter;
        };

    createNumericEffecter(0x830, PLDM_SENSOR_UNIT_DEGRESS_C, 10, 80,
                          "static_power_temp_completed");
    createNumericEffecter(0x831, PLDM_SENSOR_UNIT_NONE, 1, 100,
                          "static_power_workload_completed");
    createNumericEffecter(0x832, PLDM_SENSOR_UNIT_HERTZ, 20, 200,
                          "static_power_clock_completed");
    auto staticPowerPowerEffecter = createNumericEffecter(
        0x833, PLDM_SENSOR_UNIT_WATTS, 5, 250, "static_power_power_completed");
    createNumericEffecter(0x834, PLDM_SENSOR_UNIT_COUNTS, 0, 128,
                          "PowerHint_cores_completed");

    nvidia::nvidiaInitTerminus(terminus);

    ASSERT_EQ(1u, staticPowerPowerEffecter->oemIntfs.size());
    auto staticPowerIntf = std::dynamic_pointer_cast<OemStaticPowerHintInft>(
        staticPowerPowerEffecter->oemIntfs[0]);
    ASSERT_NE(nullptr, staticPowerIntf);

    staticPowerIntf->estimationTaskHandle.emplace();
    staticPowerIntf->estimationTaskHandle->second.emplace(PLDM_SUCCESS);
    ASSERT_EQ(PLDM_SUCCESS, terminusManager.clearQueuedResponses());
    auto setResp0 = makeSetNumericEffecterValueResp();
    auto getResp0 = makeGetNumericEffecterValueResp(
        PLDM_EFFECTER_DATA_SIZE_UINT8,
        EFFECTER_OPER_STATE_ENABLED_NOUPDATEPENDING);
    auto setResp1 = makeSetNumericEffecterValueResp();
    auto getResp1 = makeGetNumericEffecterValueResp(
        PLDM_EFFECTER_DATA_SIZE_UINT8,
        EFFECTER_OPER_STATE_ENABLED_NOUPDATEPENDING);
    auto setResp2 = makeSetNumericEffecterValueResp();
    auto getResp2 = makeGetNumericEffecterValueResp(
        PLDM_EFFECTER_DATA_SIZE_UINT8,
        EFFECTER_OPER_STATE_ENABLED_NOUPDATEPENDING);
    auto setResp3 = makeSetNumericEffecterValueResp();
    auto getResp3 = makeGetNumericEffecterValueResp(
        PLDM_EFFECTER_DATA_SIZE_UINT8,
        EFFECTER_OPER_STATE_ENABLED_NOUPDATEPENDING);
    auto getResp4 = makeGetNumericEffecterValueResp(
        PLDM_EFFECTER_DATA_SIZE_UINT8,
        EFFECTER_OPER_STATE_ENABLED_NOUPDATEPENDING);
    ASSERT_EQ(PLDM_SUCCESS, terminusManager.enqueueResponse(setResp0));
    ASSERT_EQ(PLDM_SUCCESS, terminusManager.enqueueResponse(getResp0));
    ASSERT_EQ(PLDM_SUCCESS, terminusManager.enqueueResponse(setResp1));
    ASSERT_EQ(PLDM_SUCCESS, terminusManager.enqueueResponse(getResp1));
    ASSERT_EQ(PLDM_SUCCESS, terminusManager.enqueueResponse(setResp2));
    ASSERT_EQ(PLDM_SUCCESS, terminusManager.enqueueResponse(getResp2));
    ASSERT_EQ(PLDM_SUCCESS, terminusManager.enqueueResponse(setResp3));
    ASSERT_EQ(PLDM_SUCCESS, terminusManager.enqueueResponse(getResp3));
    ASSERT_EQ(PLDM_SUCCESS, terminusManager.enqueueResponse(getResp4));

    EXPECT_NO_THROW(staticPowerIntf->estimatePower(
        staticPowerIntf->minCpuClockFrequency(),
        staticPowerIntf->minWorkloadFactor(), staticPowerIntf->minTemperature(),
        staticPowerIntf->minNumberOfCores()));
    runEventLoopForMilliseconds(10);
}

TEST_F(TerminusTest, nvidiaUpdateAssociationsOemCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000159");
    Terminus terminus(0x59, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis59"};

    StateSetData linkStateData =
        std::make_tuple(static_cast<uint16_t>(PLDM_STATESET_ID_LINKSTATE),
                        PossibleStates{PLDM_STATESET_LINK_STATE_DISCONNECTED,
                                       PLDM_STATESET_LINK_STATE_CONNECTED});
    StateSetData performanceStateData =
        std::make_tuple(static_cast<uint16_t>(PLDM_STATESET_ID_PERFORMANCE),
                        PossibleStates{PLDM_STATESET_PERFORMANCE_NORMAL,
                                       PLDM_STATESET_PERFORMANCE_THROTTLED});

    auto createStateSensor = [&](uint16_t sensorId, EntityType entityType,
                                 const StateSetData& stateSetData) {
        StateSetInfo info =
            std::make_tuple(EntityInfo{1, entityType, 1},
                            std::vector<StateSetData>{stateSetData});
        auto sensor = std::make_shared<StateSensor>(
            terminus.getTid(), false, sensorId, info, nullptr, associationPath,
            nullptr);
        terminus.stateSensors.emplace_back(sensor);
        return sensor;
    };

    auto ethSensor =
        createStateSensor(0x801, PLDM_ENTITY_ETHERNET, linkStateData);
    auto ethSensorFallback =
        createStateSensor(0x802, PLDM_ENTITY_ETHERNET, linkStateData);
    auto ibSensor =
        createStateSensor(0x803, PLDM_ENTITY_INFINIBAND, linkStateData);
    auto memSensorCpu0 = createStateSensor(0x804, PLDM_ENTITY_MEMORY_CONTROLLER,
                                           performanceStateData);
    auto memSensorUnknown = createStateSensor(
        0x805, PLDM_ENTITY_MEMORY_CONTROLLER, performanceStateData);

    ethSensor->setInventoryPaths({associationPath}, false);
    ethSensorFallback->setInventoryPaths({associationPath}, false);
    ibSensor->setInventoryPaths({associationPath}, false);
    memSensorCpu0->setInventoryPaths(
        {"/xyz/openbmc_project/inventory/system/chassis/chassis59/CPU_0"},
        false);
    memSensorUnknown->setInventoryPaths(
        {"/xyz/openbmc_project/inventory/system/chassis/chassis59/cpu_unknown"},
        false);

    std::vector<pldm::dbus::PathAssociation> portAssociations{
        {"chassis", "all_states", associationPath},
        {"associated_port", "associated_port",
         "/xyz/openbmc_project/inventory/system/fabrics/fabric0/port0"}};
    const std::string ethernetProtocol{
        "xyz.openbmc_project.Inventory.Decorator.PortInfo.PortProtocol.Ethernet"};
    terminus.sensorPortInfoOverwriteTbl[0x801] = std::make_tuple(
        PortType::UpstreamPort, ethernetProtocol, 25000, portAssociations);
    terminus.sensorPortInfoOverwriteTbl[0x802] = std::make_tuple(
        PortType::BidirectionalPort, std::string(""), 10000, portAssociations);
    terminus.sensorPortInfoOverwriteTbl[0x803] = std::make_tuple(
        PortType::DownstreamPort, std::string(""), 50000, portAssociations);

    auto sensorEventInfo = std::make_shared<pldm::utils::SensorEventInfo>();
    sensorEventInfo->impactedComponent = "CoverageComponent";
    sensorEventInfo->eventIdsMap["LinkDown"] = "ResourceEvent.1.0.LinkDown";
    terminus.sensorEventInfoOverwriteTbl[0x801] = sensorEventInfo;
    terminus.sensorEventInfoOverwriteTbl[0x803] = sensorEventInfo;

    auto numericSensorPdr = makeNumericSensorValuePdrStruct(0x901);
    std::string numericSensorName{"oem_numeric_sensor_901"};
    auto numericSensor = std::make_shared<NumericSensor>(
        terminus.getTid(), false, numericSensorPdr, numericSensorName,
        associationPath, nullptr);
    terminus.numericSensors.emplace_back(numericSensor);
    terminus.sensorEventInfoOverwriteTbl[0x901] = sensorEventInfo;

    std::string switchType{
        "xyz.openbmc_project.Inventory.Item.Switch.SwitchType.Ethernet"};
    std::vector<std::string> switchProtocols{
        "xyz.openbmc_project.Inventory.Item.Switch.SwitchType.Ethernet",
        "xyz.openbmc_project.Inventory.Item.Switch.SwitchType.PCIe"};
    std::vector<pldm::dbus::PathAssociation> switchAssociations{
        {"chassis", "all_states", associationPath}};
    terminus.switchBandwidthSensor =
        std::make_shared<oem_nvidia::SwitchBandwidthSensor>(
            terminus.getTid(), "switch_bandwidth_cov", switchType,
            switchProtocols, switchAssociations);

    auto updateRc =
        syncWaitWithDbusIo(nvidia::nvidiaUpdateAssociations(terminus));
    ASSERT_TRUE(updateRc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*updateRc));

    auto ethStateSet = std::dynamic_pointer_cast<StateSetEthIBPortLinkState>(
        ethSensor->stateSets[0]);
    auto ethFallbackStateSet =
        std::dynamic_pointer_cast<StateSetEthIBPortLinkState>(
            ethSensorFallback->stateSets[0]);
    auto ibStateSet = std::dynamic_pointer_cast<StateSetEthIBPortLinkState>(
        ibSensor->stateSets[0]);
    ASSERT_NE(nullptr, ethStateSet);
    ASSERT_NE(nullptr, ethFallbackStateSet);
    ASSERT_NE(nullptr, ibStateSet);
    EXPECT_TRUE(ethStateSet->isDerivedSensorAssociated());
    EXPECT_TRUE(ethFallbackStateSet->isDerivedSensorAssociated());
    EXPECT_TRUE(ibStateSet->isDerivedSensorAssociated());
    EXPECT_EQ("switch_bandwidth_cov",
              terminus.switchBandwidthSensor->getSensorName());
    EXPECT_GT(terminus.switchBandwidthSensor->switchIntf->maxBandwidth(), 0);

    EXPECT_NE(nullptr, ethSensor->getSensorEventInfo());
    EXPECT_NE(nullptr, ibSensor->getSensorEventInfo());
    EXPECT_NE(nullptr, numericSensor->getSensorEventInfo());

    auto updateSecondRc =
        syncWaitWithDbusIo(nvidia::nvidiaUpdateAssociations(terminus));
    ASSERT_TRUE(updateSecondRc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*updateSecondRc));

    auto memPerformanceStateSet =
        std::dynamic_pointer_cast<StateSetMemoryPerformance>(
            memSensorCpu0->stateSets[0]);
    ASSERT_NE(nullptr, memPerformanceStateSet);
    memPerformanceStateSet->updateShmemReading("Value");
}

TEST_F(TerminusTest,
       nvidiaUpdateAssociationsUpdatesEventInfoWhenStateSetIsMissingCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000017a");
    Terminus terminus(0xBA, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassisBA"};

    StateSetData linkStateData =
        std::make_tuple(static_cast<uint16_t>(PLDM_STATESET_ID_LINKSTATE),
                        PossibleStates{PLDM_STATESET_LINK_STATE_DISCONNECTED,
                                       PLDM_STATESET_LINK_STATE_CONNECTED});
    StateSetInfo info =
        std::make_tuple(EntityInfo{1, PLDM_ENTITY_ETHERNET, 1},
                        std::vector<StateSetData>{linkStateData});
    auto sensor =
        std::make_shared<StateSensor>(terminus.getTid(), false, 0x840, info,
                                      nullptr, associationPath, nullptr);
    terminus.stateSensors.emplace_back(sensor);
    sensor->setInventoryPaths({associationPath}, false);
    sensor->stateSets[0].reset();

    std::vector<pldm::dbus::PathAssociation> portAssociations{
        {"chassis", "all_states", associationPath},
        {"associated_port", "associated_port",
         "/xyz/openbmc_project/inventory/system/fabrics/fabricBA/port0"}};
    terminus.sensorPortInfoOverwriteTbl[0x840] = std::make_tuple(
        PortType::UpstreamPort, std::string(""), 25000, portAssociations);
    terminus.sensorEventInfoOverwriteTbl[0x840] =
        std::make_shared<pldm::utils::SensorEventInfo>(
            "CoveragePort", std::unordered_map<std::string, std::string>{
                                {"LinkDown", "ResourceEvent.1.0.LinkDown"}});

    auto updateRc =
        syncWaitWithDbusIo(nvidia::nvidiaUpdateAssociations(terminus));
    ASSERT_TRUE(updateRc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*updateRc));
    ASSERT_NE(nullptr, sensor->getSensorEventInfo());
    EXPECT_EQ("CoveragePort", sensor->getSensorEventInfo()->impactedComponent);
}

TEST_F(TerminusTest, nvidiaUpdateAssociationsEmptyPortProtocolFallbackCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000017b");
    Terminus terminus(0xBB, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassisBB"};

    StateSetData linkStateData =
        std::make_tuple(static_cast<uint16_t>(PLDM_STATESET_ID_LINKSTATE),
                        PossibleStates{PLDM_STATESET_LINK_STATE_DISCONNECTED,
                                       PLDM_STATESET_LINK_STATE_CONNECTED});
    StateSetInfo info =
        std::make_tuple(EntityInfo{1, PLDM_ENTITY_ETHERNET, 1},
                        std::vector<StateSetData>{linkStateData});
    auto sensor =
        std::make_shared<StateSensor>(terminus.getTid(), false, 0x841, info,
                                      nullptr, associationPath, nullptr);
    terminus.stateSensors.emplace_back(sensor);
    sensor->setInventoryPaths({associationPath}, false);

    std::vector<pldm::dbus::PathAssociation> portAssociations{
        {"chassis", "all_states", associationPath},
        {"associated_port", "associated_port",
         "/xyz/openbmc_project/inventory/system/fabrics/fabricBB/port0"}};
    terminus.sensorPortInfoOverwriteTbl[0x841] = std::make_tuple(
        PortType::DownstreamPort, std::string(""), 40000, portAssociations);

    auto updateRc =
        syncWaitWithDbusIo(nvidia::nvidiaUpdateAssociations(terminus));
    ASSERT_TRUE(updateRc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*updateRc));

    auto stateSet = std::dynamic_pointer_cast<StateSetEthIBPortLinkState>(
        sensor->stateSets[0]);
    ASSERT_NE(nullptr, stateSet);
    EXPECT_EQ("chassisBB", sensor->getAssociationEntityId());
}

TEST_F(TerminusTest, nvidiaUpdateAssociationsConfiguredPortProtocolCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000017d");
    Terminus terminus(0xBD, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassisBD"};

    StateSetData linkStateData =
        std::make_tuple(static_cast<uint16_t>(PLDM_STATESET_ID_LINKSTATE),
                        PossibleStates{PLDM_STATESET_LINK_STATE_DISCONNECTED,
                                       PLDM_STATESET_LINK_STATE_CONNECTED});
    StateSetInfo info =
        std::make_tuple(EntityInfo{1, PLDM_ENTITY_ETHERNET, 1},
                        std::vector<StateSetData>{linkStateData});
    auto sensor =
        std::make_shared<StateSensor>(terminus.getTid(), false, 0x84D, info,
                                      nullptr, associationPath, nullptr);
    terminus.stateSensors.emplace_back(sensor);
    sensor->setInventoryPaths({associationPath}, false);

    std::vector<pldm::dbus::PathAssociation> portAssociations{
        {"chassis", "all_states", associationPath}};
    terminus.sensorPortInfoOverwriteTbl[0x84D] = std::make_tuple(
        PortType::UpstreamPort,
        std::string(
            "xyz.openbmc_project.Inventory.Decorator.PortInfo.PortProtocol.InfiniBand"),
        100000, portAssociations);

    auto updateRc =
        syncWaitWithDbusIo(nvidia::nvidiaUpdateAssociations(terminus));
    ASSERT_TRUE(updateRc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*updateRc));
    EXPECT_EQ("chassisBD", sensor->getAssociationEntityId());
}

TEST_F(TerminusTest, nvidiaUpdateAssociationsConfiguredEthernetProtocolCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000017f");
    Terminus terminus(0xBF, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassisBF"};

    StateSetData linkStateData =
        std::make_tuple(static_cast<uint16_t>(PLDM_STATESET_ID_LINKSTATE),
                        PossibleStates{PLDM_STATESET_LINK_STATE_DISCONNECTED,
                                       PLDM_STATESET_LINK_STATE_CONNECTED});
    StateSetInfo info =
        std::make_tuple(EntityInfo{1, PLDM_ENTITY_ETHERNET, 1},
                        std::vector<StateSetData>{linkStateData});
    auto sensor =
        std::make_shared<StateSensor>(terminus.getTid(), false, 0x84F, info,
                                      nullptr, associationPath, nullptr);
    terminus.stateSensors.emplace_back(sensor);
    sensor->setInventoryPaths({associationPath}, false);

    std::vector<pldm::dbus::PathAssociation> portAssociations{
        {"chassis", "all_states", associationPath},
        {"associated_port", "associated_port",
         "/xyz/openbmc_project/inventory/system/fabrics/fabricBF/port0"}};
    terminus.sensorPortInfoOverwriteTbl[0x84F] = std::make_tuple(
        PortType::UpstreamPort,
        std::string(
            "xyz.openbmc_project.Inventory.Decorator.PortInfo.PortProtocol.Ethernet"),
        50000, portAssociations);

    auto updateRc =
        syncWaitWithDbusIo(nvidia::nvidiaUpdateAssociations(terminus));
    ASSERT_TRUE(updateRc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*updateRc));
    EXPECT_EQ("chassisBF", sensor->getAssociationEntityId());
}

TEST_F(TerminusTest, nvidiaUpdateAssociationsInfiniBandFallbackCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000017e");
    Terminus terminus(0xBE, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassisBE"};

    StateSetData linkStateData =
        std::make_tuple(static_cast<uint16_t>(PLDM_STATESET_ID_LINKSTATE),
                        PossibleStates{PLDM_STATESET_LINK_STATE_DISCONNECTED,
                                       PLDM_STATESET_LINK_STATE_CONNECTED});
    StateSetInfo info =
        std::make_tuple(EntityInfo{1, PLDM_ENTITY_INFINIBAND, 1},
                        std::vector<StateSetData>{linkStateData});
    auto sensor =
        std::make_shared<StateSensor>(terminus.getTid(), false, 0x84E, info,
                                      nullptr, associationPath, nullptr);
    terminus.stateSensors.emplace_back(sensor);
    sensor->setInventoryPaths({associationPath}, false);

    std::vector<pldm::dbus::PathAssociation> portAssociations{
        {"chassis", "all_states", associationPath}};
    terminus.sensorPortInfoOverwriteTbl[0x84E] = std::make_tuple(
        PortType::DownstreamPort, std::string(""), 100000, portAssociations);

    auto updateRc =
        syncWaitWithDbusIo(nvidia::nvidiaUpdateAssociations(terminus));
    ASSERT_TRUE(updateRc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*updateRc));
    EXPECT_EQ("chassisBE", sensor->getAssociationEntityId());
}

TEST_F(TerminusTest, nvidiaUpdateAssociationsWithoutSwitchSensorCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000017c");
    Terminus terminus(0xBC, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassisBC"};

    StateSetData linkStateData =
        std::make_tuple(static_cast<uint16_t>(PLDM_STATESET_ID_LINKSTATE),
                        PossibleStates{PLDM_STATESET_LINK_STATE_DISCONNECTED,
                                       PLDM_STATESET_LINK_STATE_CONNECTED});
    StateSetInfo info =
        std::make_tuple(EntityInfo{1, PLDM_ENTITY_ETHERNET, 1},
                        std::vector<StateSetData>{linkStateData});
    auto sensor =
        std::make_shared<StateSensor>(terminus.getTid(), false, 0x842, info,
                                      nullptr, associationPath, nullptr);
    terminus.stateSensors.emplace_back(sensor);
    sensor->setInventoryPaths({associationPath}, false);

    std::vector<pldm::dbus::PathAssociation> portAssociations{
        {"chassis", "all_states", associationPath},
        {"associated_port", "associated_port",
         "/xyz/openbmc_project/inventory/system/fabrics/fabricBC/port0"}};
    terminus.sensorPortInfoOverwriteTbl[0x842] = std::make_tuple(
        PortType::UpstreamPort, std::string(""), 25000, portAssociations);
    terminus.sensorEventInfoOverwriteTbl[0x842] =
        std::make_shared<pldm::utils::SensorEventInfo>(
            "CoverageNoSwitch",
            std::unordered_map<std::string, std::string>{
                {"LinkDown", "ResourceEvent.1.0.LinkDown"}});

    auto updateRc =
        syncWaitWithDbusIo(nvidia::nvidiaUpdateAssociations(terminus));
    ASSERT_TRUE(updateRc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*updateRc));

    auto ethStateSet = std::dynamic_pointer_cast<StateSetEthIBPortLinkState>(
        sensor->stateSets[0]);
    ASSERT_NE(nullptr, ethStateSet);
    EXPECT_FALSE(ethStateSet->isDerivedSensorAssociated());
    ASSERT_NE(nullptr, sensor->getSensorEventInfo());
    EXPECT_EQ("CoverageNoSwitch",
              sensor->getSensorEventInfo()->impactedComponent);
}

TEST_F(TerminusTest,
       nvidiaUpdateAssociationsMissingPortInfoStillUpdatesEventCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000017d");
    Terminus terminus(0xBD, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassisBD"};

    StateSetData linkStateData =
        std::make_tuple(static_cast<uint16_t>(PLDM_STATESET_ID_LINKSTATE),
                        PossibleStates{PLDM_STATESET_LINK_STATE_DISCONNECTED,
                                       PLDM_STATESET_LINK_STATE_CONNECTED});
    StateSetInfo info =
        std::make_tuple(EntityInfo{1, PLDM_ENTITY_ETHERNET, 1},
                        std::vector<StateSetData>{linkStateData});
    auto sensor =
        std::make_shared<StateSensor>(terminus.getTid(), false, 0x843, info,
                                      nullptr, associationPath, nullptr);
    terminus.stateSensors.emplace_back(sensor);
    sensor->setInventoryPaths({associationPath}, false);

    terminus.sensorEventInfoOverwriteTbl[0x843] =
        std::make_shared<pldm::utils::SensorEventInfo>(
            "CoverageMissingPortInfo",
            std::unordered_map<std::string, std::string>{
                {"LinkDown", "ResourceEvent.1.0.LinkDown"}});

    auto updateRc =
        syncWaitWithDbusIo(nvidia::nvidiaUpdateAssociations(terminus));
    ASSERT_TRUE(updateRc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*updateRc));

    auto ethStateSet = std::dynamic_pointer_cast<StateSetEthIBPortLinkState>(
        sensor->stateSets[0]);
    ASSERT_NE(nullptr, ethStateSet);
    EXPECT_FALSE(ethStateSet->isDerivedSensorAssociated());
    ASSERT_NE(nullptr, sensor->getSensorEventInfo());
    EXPECT_EQ("CoverageMissingPortInfo",
              sensor->getSensorEventInfo()->impactedComponent);
}

TEST_F(TerminusTest,
       nvidiaUpdateAssociationsMemoryPerformanceMissingProcModuleCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000017b");
    Terminus terminus(0xBB, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassisBB"};

    StateSetData performanceStateData =
        std::make_tuple(static_cast<uint16_t>(PLDM_STATESET_ID_PERFORMANCE),
                        PossibleStates{PLDM_STATESET_PERFORMANCE_NORMAL,
                                       PLDM_STATESET_PERFORMANCE_THROTTLED});
    StateSetInfo info =
        std::make_tuple(EntityInfo{1, PLDM_ENTITY_MEMORY_CONTROLLER, 1},
                        std::vector<StateSetData>{performanceStateData});
    auto sensor =
        std::make_shared<StateSensor>(terminus.getTid(), false, 0x841, info,
                                      nullptr, associationPath, nullptr);
    terminus.stateSensors.emplace_back(sensor);
    sensor->setInventoryPaths(
        {"/xyz/openbmc_project/inventory/system/chassis/chassisBB/CPU_0"},
        false);

    addAssociation(
        terminus, 1,
        std::make_pair(EntityInfo{PLDM_PLATFORM_ENTITY_SYSTEM_CONTAINER_ID,
                                  PLDM_ENTITY_PROC, 1},
                       std::set<EntityInfo>{}));
    terminus.sensorEventInfoOverwriteTbl[0x841] =
        std::make_shared<pldm::utils::SensorEventInfo>(
            "CoverageMemory",
            std::unordered_map<std::string, std::string>{
                {"MemoryThrottle",
                 "ResourceEvent.1.0.ResourceErrorsDetected"}});

    auto updateRc =
        syncWaitWithDbusIo(nvidia::nvidiaUpdateAssociations(terminus));
    ASSERT_TRUE(updateRc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*updateRc));
    ASSERT_NE(nullptr, sensor->getSensorEventInfo());
    EXPECT_EQ("CoverageMemory",
              sensor->getSensorEventInfo()->impactedComponent);
}

TEST_F(
    TerminusTest,
    nvidiaUpdateAssociationsMemoryPerformanceUsesLaterProcModuleAncestorCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000017f");
    Terminus terminus(0xBF, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassisBF"};

    StateSetData performanceStateData =
        std::make_tuple(static_cast<uint16_t>(PLDM_STATESET_ID_PERFORMANCE),
                        PossibleStates{PLDM_STATESET_PERFORMANCE_NORMAL,
                                       PLDM_STATESET_PERFORMANCE_THROTTLED});
    StateSetInfo info =
        std::make_tuple(EntityInfo{41, PLDM_ENTITY_MEMORY_CONTROLLER, 1},
                        std::vector<StateSetData>{performanceStateData});
    auto sensor =
        std::make_shared<StateSensor>(terminus.getTid(), false, 0x84F, info,
                                      nullptr, associationPath, nullptr);
    terminus.stateSensors.emplace_back(sensor);
    sensor->setInventoryPaths(
        {"/xyz/openbmc_project/inventory/system/chassis/chassisBF/CPU_0"},
        false);

    addAssociation(terminus, 41,
                   std::make_pair(EntityInfo{30, PLDM_ENTITY_PROC, 1},
                                  std::set<EntityInfo>{}));
    addAssociation(terminus, 30,
                   std::make_pair(EntityInfo{20, PLDM_ENTITY_SYS_BOARD, 1},
                                  std::set<EntityInfo>{
                                      EntityInfo{30, PLDM_ENTITY_PROC, 1}}));
    addAssociation(
        terminus, 20,
        std::make_pair(
            EntityInfo{PLDM_PLATFORM_ENTITY_SYSTEM_CONTAINER_ID,
                       PLDM_ENTITY_PROC_IO_MODULE, 4},
            std::set<EntityInfo>{EntityInfo{20, PLDM_ENTITY_SYS_BOARD, 1}}));

    auto updateRc =
        syncWaitWithDbusIo(nvidia::nvidiaUpdateAssociations(terminus));
    ASSERT_TRUE(updateRc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*updateRc));
}

TEST_F(
    TerminusTest,
    nvidiaUpdateAssociationsMemoryPerformanceUsesTerminusInstanceOverrideCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000180");
    Terminus terminus(0xC0, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setInstance(12);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassisC0"};

    StateSetData performanceStateData =
        std::make_tuple(static_cast<uint16_t>(PLDM_STATESET_ID_PERFORMANCE),
                        PossibleStates{PLDM_STATESET_PERFORMANCE_NORMAL,
                                       PLDM_STATESET_PERFORMANCE_THROTTLED});
    StateSetInfo info =
        std::make_tuple(EntityInfo{51, PLDM_ENTITY_MEMORY_CONTROLLER, 1},
                        std::vector<StateSetData>{performanceStateData});
    auto sensor =
        std::make_shared<StateSensor>(terminus.getTid(), false, 0x850, info,
                                      nullptr, associationPath, nullptr);
    terminus.stateSensors.emplace_back(sensor);
    sensor->setInventoryPaths(
        {"/xyz/openbmc_project/inventory/system/chassis/chassisC0/CPU_0"},
        false);

    addAssociation(terminus, 51,
                   std::make_pair(EntityInfo{40, PLDM_ENTITY_PROC, 1},
                                  std::set<EntityInfo>{}));
    addAssociation(
        terminus, 40,
        std::make_pair(
            EntityInfo{PLDM_PLATFORM_ENTITY_SYSTEM_CONTAINER_ID,
                       PLDM_ENTITY_PROC_IO_MODULE, 7},
            std::set<EntityInfo>{EntityInfo{40, PLDM_ENTITY_PROC, 1}}));

    auto updateRc =
        syncWaitWithDbusIo(nvidia::nvidiaUpdateAssociations(terminus));
    ASSERT_TRUE(updateRc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*updateRc));
}

TEST_F(TerminusTest, sensorNameForPrefixesTheAuxNameLikeTheSensorNames)
{
    std::string uuid("00000000-0000-0000-0000-0000000001d6");
    Terminus terminus(0xD6, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    // without a terminus name, sensors keep their auxiliary names
    EXPECT_EQ("TempLimit_0",
              terminus.sensorNameFor(PLDM_ENTITY_PROC, "TempLimit_0"));

    terminus.setTerminusName("ProcessorModule_0");
    terminus.setCpuIndex(1);
    EXPECT_EQ("ProcessorModule_0_CPU_1_TempLimit_0",
              terminus.sensorNameFor(PLDM_ENTITY_PROC, "TempLimit_0"));
    EXPECT_EQ("ProcessorModule_0_Vreg_1_CpuPower_0",
              terminus.sensorNameFor(PLDM_ENTITY_POWER_SUPPLY, "CpuPower_0"));
    // an entity type without a tag
    EXPECT_EQ("ProcessorModule_0_Board_0",
              terminus.sensorNameFor(PLDM_ENTITY_SYS_BOARD, "Board_0"));
}

TEST_F(TerminusTest, nvidiaUpdateAssociationsTakesTheRolesOfTheRecord)
{
    // Each role of the record is the auxiliary name of one sensor or
    // effecter of the terminus. A role goes to the one whose name is that
    // auxiliary name after the name prefix of its entity type, also when
    // old firmware put the entity tag into the auxiliary name. A name that
    // merely contains it has no role, and a role the record lacks goes to
    // none.
    std::string uuid("00000000-0000-0000-0000-0000000001d7");
    Terminus terminus(0xD7, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("ProcessorModule_0");
    terminus.setCpuIndex(1);
    const std::string chassis{
        "/xyz/openbmc_project/inventory/system/chassis/ProcessorModule_0"};
    systemInventoryPath() = chassis;
    namespace em = pldm::em_device;
    const std::map<std::string, std::string> recordRoles{
        {em::primaryTemperatureSensor, "TempLimit_0"},
        {em::primaryPowerSensor, "EnforcedEDPc_0"},
        {em::primaryCpupowerSensor, "CpuPower_0"},
        {em::primaryPowerControl, "TDPPowerNonvolatile_0"}};
    // the auxiliary name and entity type of each sensor and effecter
    const std::vector<std::pair<std::string, uint16_t>> sensors{
        {"TempLimit_0", PLDM_ENTITY_PROC},
        {"TempLimit_01", PLDM_ENTITY_PROC},
        {"Max_TempLimit_0", PLDM_ENTITY_PROC},
        // old firmware: the entity tag is in the auxiliary name
        {"CPU_1_EnforcedEDPc_0", PLDM_ENTITY_PROC},
        {"CpuPower_0", PLDM_ENTITY_POWER_SUPPLY}};
    const std::vector<std::pair<std::string, uint16_t>> effecters{
        {"TDPPowerNonvolatile_0", PLDM_ENTITY_PROC},
        {"TDPPowerNonvolatile_01", PLDM_ENTITY_PROC}};

    // role -> (name, chassis path) of each primary_* association, one
    // entry per association so that a duplicate shows
    using Holders =
        std::map<std::string, std::vector<std::pair<std::string, std::string>>>;
    auto rolesAfterUpdate =
        [&](const std::map<std::string, std::string>& sensorRoles) {
            terminus.numericSensors.clear();
            terminus.numericEffecters.clear();
            terminus.sensorAuxiliaryNamesTbl.clear();
            terminus.effecterAuxiliaryNamesTbl.clear();
            terminus.sensorRoles = sensorRoles;
            uint16_t id = 0x900;
            for (const auto& [auxName, entityType] : sensors)
            {
                terminus.sensorAuxiliaryNamesTbl.emplace_back(
                    std::make_shared<SensorAuxiliaryNames>(
                        id, 1,
                        pldm::platform_mc::AuxiliaryNames{{{"en", auxName}}}));
                terminus.addNumericSensor(
                    makeNumericSensorValuePdrStruct(id++, entityType));
            }
            for (const auto& [auxName, entityType] : effecters)
            {
                terminus.effecterAuxiliaryNamesTbl.emplace_back(
                    std::make_shared<EffecterAuxiliaryNames>(
                        id, 1,
                        pldm::platform_mc::AuxiliaryNames{{{"en", auxName}}}));
                // a CPU power effecter: chassis/power_controls
                std::shared_ptr<pldm_numeric_effecter_value_pdr> pdr =
                    makeNumericEffecterValuePdrStruct(id++, entityType);
                pdr->base_unit = PLDM_SENSOR_UNIT_WATTS;
                pdr->effecter_auxiliary_names = true;
                terminus.addNumericEffecter(pdr);
            }
            EXPECT_EQ(sensors.size(), terminus.numericSensors.size());
            EXPECT_EQ(effecters.size(), terminus.numericEffecters.size());

            auto rc =
                syncWaitWithDbusIo(nvidia::nvidiaUpdateAssociations(terminus));
            EXPECT_TRUE(rc.has_value());
            if (rc)
            {
                EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*rc));
            }

            Holders holders;
            auto collect =
                [&holders](const std::string& name, const auto& associations) {
                    for (const auto& [fwd, rev, path] : associations)
                    {
                        if (fwd == "chassis" && rev.starts_with("primary_"))
                        {
                            holders[rev].emplace_back(name, path);
                        }
                    }
                };
            for (const auto& sensor : terminus.numericSensors)
            {
                collect(sensor->getSensorName(),
                        sensor->associationDefinitionsIntf->associations());
            }
            for (const auto& effecter : terminus.numericEffecters)
            {
                collect(effecter->effecterName, effecter->getAssociation());
            }
            return holders;
        };

    const std::map<std::string, std::string> holderOf{
        {em::primaryTemperatureSensor, "ProcessorModule_0_CPU_1_TempLimit_0"},
        {em::primaryPowerSensor, "ProcessorModule_0_CPU_1_EnforcedEDPc_0"},
        {em::primaryCpupowerSensor, "ProcessorModule_0_Vreg_1_CpuPower_0"},
        {em::primaryPowerControl,
         "ProcessorModule_0_CPU_1_TDPPowerNonvolatile_0"}};
    Holders expected;
    for (const auto& [role, name] : holderOf)
    {
        expected[role] = {{name, chassis}};
    }
    EXPECT_EQ(expected, rolesAfterUpdate(recordRoles));
    EXPECT_TRUE(terminus.unmatchedSensorRoles.empty());

    // A record with one role, and none.
    for (const auto& [role, auxName] : recordRoles)
    {
        EXPECT_EQ((Holders{{role, {{holderOf.at(role), chassis}}}}),
                  rolesAfterUpdate({{role, auxName}}))
            << role;
    }
    EXPECT_EQ(Holders{}, rolesAfterUpdate({}));

    // A role whose name is no auxiliary name of the terminus, also the full
    // name of a sensor, or empty, goes to none; all but the empty one are
    // logged.
    for (const auto& auxName :
         {std::string("TempLimit_9"), holderOf.at(em::primaryTemperatureSensor),
          std::string()})
    {
        EXPECT_EQ(Holders{},
                  rolesAfterUpdate({{em::primaryTemperatureSensor, auxName}}))
            << auxName;
    }
    const std::set<std::pair<std::string, std::string>> unmatched{
        {em::primaryTemperatureSensor, "TempLimit_9"},
        {em::primaryTemperatureSensor,
         holderOf.at(em::primaryTemperatureSensor)}};
    EXPECT_EQ(unmatched, terminus.unmatchedSensorRoles);

    // A sensor that the record renames (AuxNames) has the record's name, not
    // the name of its auxiliary name after the prefix: it gets no role, and
    // the role is logged.
    terminus.sensorAuxNameOverwriteTbl[0x900] = std::make_tuple(
        pldm::platform_mc::AuxiliaryNames{{{"en", "CPU_Temp"}}}, chassis);
    EXPECT_EQ(Holders{}, rolesAfterUpdate(
                             {{em::primaryTemperatureSensor, "TempLimit_0"}}));
    EXPECT_EQ("CPU_Temp", terminus.numericSensors.front()->getSensorName());
    EXPECT_TRUE(terminus.unmatchedSensorRoles.contains(
        {em::primaryTemperatureSensor, "TempLimit_0"}));
}

TEST_F(TerminusTest, nvidiaEnergyCountPdrParserCoverageMatrix)
{
    auto createVendorData = [](uint8_t sensorDataSize) {
        pldm_oem_energycount_numeric_sensor_value_pdr pdr{};
        pdr.terminus_handle = 1;
        pdr.nvidia_oem_pdr_type = static_cast<uint8_t>(
            nvidia::NvidiaOemPdrType::NVIDIA_OEM_PDR_TYPE_SENSOR_ENERGYCOUNT);
        pdr.sensor_id = 0x77;
        pdr.entity_type = PLDM_ENTITY_SYS_BOARD;
        pdr.entity_instance_num = 1;
        pdr.container_id = 1;
        pdr.base_unit = PLDM_SENSOR_UNIT_WATTS;
        pdr.sensor_data_size = sensorDataSize;
        pdr.update_interval = 1.0f;
        switch (sensorDataSize)
        {
            case PLDM_SENSOR_DATA_SIZE_UINT8:
            case PLDM_SENSOR_DATA_SIZE_SINT8:
                pdr.max_readable.value_u8 = 0x7F;
                pdr.min_readable.value_u8 = 0x01;
                break;
            case PLDM_SENSOR_DATA_SIZE_UINT16:
            case PLDM_SENSOR_DATA_SIZE_SINT16:
                pdr.max_readable.value_u16 = 0x1234;
                pdr.min_readable.value_u16 = 0x10;
                break;
            case PLDM_SENSOR_DATA_SIZE_UINT32:
            case PLDM_SENSOR_DATA_SIZE_SINT32:
                pdr.max_readable.value_u32 = 0x12345678;
                pdr.min_readable.value_u32 = 0x1000;
                break;
            case PLDM_SENSOR_DATA_SIZE_UINT64:
            case PLDM_SENSOR_DATA_SIZE_SINT64:
                pdr.max_readable.value_u64 = 0x123456789ABCDEF0ull;
                pdr.min_readable.value_u64 = 0x10000ull;
                break;
            default:
                break;
        }
        return structToBytes(pdr);
    };

    const std::array<uint8_t, 9> sensorDataSizes{
        PLDM_SENSOR_DATA_SIZE_UINT8,
        PLDM_SENSOR_DATA_SIZE_SINT8,
        PLDM_SENSOR_DATA_SIZE_UINT16,
        PLDM_SENSOR_DATA_SIZE_SINT16,
        PLDM_SENSOR_DATA_SIZE_UINT32,
        PLDM_SENSOR_DATA_SIZE_SINT32,
        PLDM_SENSOR_DATA_SIZE_UINT64,
        PLDM_SENSOR_DATA_SIZE_SINT64,
        0xFF};

    for (auto sensorDataSize : sensorDataSizes)
    {
        auto vendorData = createVendorData(sensorDataSize);
        auto parsed = nvidia::parseOEMEnergyCountNumericSensorPDR(vendorData);
        ASSERT_NE(nullptr, parsed);
    }

    std::vector<uint8_t> tooSmall(
        PLDM_PDR_OEM_ENERGYCOUNT_NUMERIC_SENSOR_PDR_MIN_LENGTH - 1, 0);
    EXPECT_EQ(nullptr, nvidia::parseOEMEnergyCountNumericSensorPDR(tooSmall));

    auto truncatedUint64VendorData =
        createVendorData(PLDM_SENSOR_DATA_SIZE_UINT64);
    truncatedUint64VendorData.resize(
        PLDM_PDR_OEM_ENERGYCOUNT_NUMERIC_SENSOR_PDR_MIN_LENGTH);
    EXPECT_EQ(nullptr, nvidia::parseOEMEnergyCountNumericSensorPDR(
                           truncatedUint64VendorData));

    auto truncatedUint32VendorData =
        createVendorData(PLDM_SENSOR_DATA_SIZE_UINT32);
    truncatedUint32VendorData.resize(
        PLDM_PDR_OEM_ENERGYCOUNT_NUMERIC_SENSOR_PDR_MIN_LENGTH +
        sizeof(uint32_t));
    EXPECT_EQ(nullptr, nvidia::parseOEMEnergyCountNumericSensorPDR(
                           truncatedUint32VendorData));

    auto truncatedSint16VendorData =
        createVendorData(PLDM_SENSOR_DATA_SIZE_SINT16);
    truncatedSint16VendorData.resize(
        PLDM_PDR_OEM_ENERGYCOUNT_NUMERIC_SENSOR_PDR_MIN_LENGTH +
        sizeof(uint16_t) - 1);
    EXPECT_EQ(nullptr, nvidia::parseOEMEnergyCountNumericSensorPDR(
                           truncatedSint16VendorData));
}

TEST_F(TerminusTest, switchBandwidthSensorCoverage)
{
    std::string switchType{
        "xyz.openbmc_project.Inventory.Item.Switch.SwitchType.Ethernet"};
    std::vector<std::string> switchProtocols{
        "xyz.openbmc_project.Inventory.Item.Switch.SwitchType.Ethernet",
        "xyz.openbmc_project.Inventory.Item.Switch.SwitchType.PCIe"};
    std::vector<pldm::dbus::PathAssociation> associations{
        {"chassis", "all_states",
         "/xyz/openbmc_project/inventory/system/chassis/chassis60"}};

    oem_nvidia::SwitchBandwidthSensor sensor(
        0x60, "switch_bandwidth_sensor_cov", switchType, switchProtocols,
        associations);
    EXPECT_EQ("switch_bandwidth_sensor_cov", sensor.getSensorName());

    sensor.updateCurrentBandwidth(std::numeric_limits<double>::quiet_NaN(),
                                  12.5);
    sensor.updateCurrentBandwidth(2.5,
                                  std::numeric_limits<double>::quiet_NaN());
    sensor.updateMaxBandwidth(100.0);
    sensor.addAssociatedSensorID(0x1234);
    sensor.updateOnSharedMemory();

    EXPECT_GT(sensor.switchIntf->maxBandwidth(), 0);
}

TEST_F(TerminusTest, nvidiaInitTerminusMirrorWattsCreatesValueIntf)
{
    std::string uuid("00000000-0000-0000-0000-000000000160");
    Terminus terminus(0x60, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/mirror0"};

    auto pdr =
        makeNumericEffecterValuePdrStruct(0x0D01, PLDM_OEM_ENTITY_TYPE_MIRROR);
    pdr->base_unit = PLDM_SENSOR_UNIT_WATTS;
    pdr->effecter_data_size = PLDM_EFFECTER_DATA_SIZE_UINT32;
    pdr->max_settable.value_u32 = 100000;
    pdr->min_settable.value_u32 = 100;
    std::string effecterName{"mirror_watts_effecter"};
    auto effecter = std::make_shared<NumericEffecter>(
        terminus.getTid(), false, pdr, effecterName, associationPath,
        terminusManager);
    terminus.numericEffecters.emplace_back(effecter);

    nvidia::nvidiaInitTerminus(terminus);

    auto* valueIntf =
        dynamic_cast<NumericEffecterValueInft*>(effecter->unitIntf.get());
    ASSERT_NE(valueIntf, nullptr);

    valueIntf->handleGetNumericEffecterValue(
        EFFECTER_OPER_STATE_ENABLED_UPDATEPENDING, 50, 40);
    EXPECT_DOUBLE_EQ(50.0, valueIntf->value());

    valueIntf->handleGetNumericEffecterValue(
        EFFECTER_OPER_STATE_ENABLED_NOUPDATEPENDING, 50, 75);
    EXPECT_DOUBLE_EQ(75.0, valueIntf->value());

    valueIntf->handleGetNumericEffecterValue(EFFECTER_OPER_STATE_DISABLED, 50,
                                             75);
    EXPECT_TRUE(std::isnan(valueIntf->value()));

    valueIntf->handleErrGetNumericEffecterValue();
    EXPECT_TRUE(std::isnan(valueIntf->value()));
}

TEST_F(TerminusTest, nvidiaInitTerminusMirrorDegreesCCreatesValueIntf)
{
    std::string uuid("00000000-0000-0000-0000-000000000161");
    Terminus terminus(0x61, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/mirror1"};

    auto pdr =
        makeNumericEffecterValuePdrStruct(0x0D02, PLDM_OEM_ENTITY_TYPE_MIRROR);
    pdr->base_unit = PLDM_SENSOR_UNIT_DEGRESS_C;
    pdr->effecter_data_size = PLDM_EFFECTER_DATA_SIZE_SINT32;
    pdr->max_settable.value_s32 = 100000;
    pdr->min_settable.value_s32 = -100000;
    std::string effecterName{"mirror_temp_effecter"};
    auto effecter = std::make_shared<NumericEffecter>(
        terminus.getTid(), false, pdr, effecterName, associationPath,
        terminusManager);
    terminus.numericEffecters.emplace_back(effecter);

    nvidia::nvidiaInitTerminus(terminus);

    auto* valueIntf =
        dynamic_cast<NumericEffecterValueInft*>(effecter->unitIntf.get());
    ASSERT_NE(valueIntf, nullptr);
}

TEST_F(TerminusTest, nvidiaInitTerminusMirrorUnsupportedUnitFallsBack)
{
    std::string uuid("00000000-0000-0000-0000-000000000162");
    Terminus terminus(0x62, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/mirror2"};

    auto pdr =
        makeNumericEffecterValuePdrStruct(0x0D03, PLDM_OEM_ENTITY_TYPE_MIRROR);
    pdr->base_unit = PLDM_SENSOR_UNIT_HERTZ;
    std::string effecterName{"mirror_hertz_effecter"};
    auto effecter = std::make_shared<NumericEffecter>(
        terminus.getTid(), false, pdr, effecterName, associationPath,
        terminusManager);
    terminus.numericEffecters.emplace_back(effecter);

    nvidia::nvidiaInitTerminus(terminus);

    auto* valueIntf =
        dynamic_cast<NumericEffecterValueInft*>(effecter->unitIntf.get());
    EXPECT_EQ(valueIntf, nullptr);
    EXPECT_NE(effecter->unitIntf.get(), nullptr);
}

TEST_F(TerminusTest, nvidiaInitTerminusMirrorValueSetterPath)
{
    std::string uuid("00000000-0000-0000-0000-000000000163");
    Terminus terminus(0x63, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/mirror3"};

    auto pdr =
        makeNumericEffecterValuePdrStruct(0x0D04, PLDM_OEM_ENTITY_TYPE_MIRROR);
    pdr->base_unit = PLDM_SENSOR_UNIT_WATTS;
    pdr->effecter_data_size = PLDM_EFFECTER_DATA_SIZE_UINT32;
    pdr->max_settable.value_u32 = 100000;
    pdr->min_settable.value_u32 = 100;
    std::string effecterName{"mirror_value_setter"};
    auto effecter = std::make_shared<NumericEffecter>(
        terminus.getTid(), false, pdr, effecterName, associationPath,
        terminusManager);
    terminus.numericEffecters.emplace_back(effecter);

    nvidia::nvidiaInitTerminus(terminus);

    auto* valueIntf =
        dynamic_cast<NumericEffecterValueInft*>(effecter->unitIntf.get());
    ASSERT_NE(valueIntf, nullptr);

    valueIntf->handleGetNumericEffecterValue(
        EFFECTER_OPER_STATE_ENABLED_NOUPDATEPENDING, 25, 25);
    EXPECT_DOUBLE_EQ(25.0, valueIntf->value());

    // Enqueue the SET response for the async SetNumericEffecterValue command
    std::vector<uint8_t> response;
    response = makeSetNumericEffecterValueResp(PLDM_SUCCESS);
    ASSERT_EQ(PLDM_SUCCESS, terminusManager.enqueueResponse(response));

    // Setting a valid value must not throw; the D-Bus value updates on the
    // next polling cycle, not synchronously
    EXPECT_NO_THROW((void)valueIntf->value(500));

    // Simulate the polling cycle returning the acknowledged value
    valueIntf->handleGetNumericEffecterValue(
        EFFECTER_OPER_STATE_ENABLED_NOUPDATEPENDING, 500, 500);
    EXPECT_DOUBLE_EQ(500.0, valueIntf->value());

    // Out-of-range values must throw before any command is sent
    EXPECT_THROW((void)valueIntf->value(200000), errors::InvalidArgument);
    EXPECT_THROW((void)valueIntf->value(50), errors::InvalidArgument);
}

TEST_F(TerminusTest, switchBandwidthSensorEmptyCollectionsCoverage)
{
    std::string switchType{
        "xyz.openbmc_project.Inventory.Item.Switch.SwitchType.Ethernet"};
    std::vector<std::string> switchProtocols{};
    std::vector<pldm::dbus::PathAssociation> associations{};

    oem_nvidia::SwitchBandwidthSensor sensor(
        0x61, "switch_bandwidth_empty_cov", switchType, switchProtocols,
        associations);
    EXPECT_EQ("switch_bandwidth_empty_cov", sensor.getSensorName());
    EXPECT_TRUE(sensor.associationDefinitionsIntf->associations().empty());
    EXPECT_TRUE(sensor.switchIntf->supportedProtocols().empty());

    sensor.updateCurrentBandwidth(std::numeric_limits<double>::quiet_NaN(),
                                  std::numeric_limits<double>::quiet_NaN());
    EXPECT_DOUBLE_EQ(0.0, sensor.switchIntf->currentBandwidth());

    sensor.updateMaxBandwidth(0.0);
    EXPECT_DOUBLE_EQ(0.0, sensor.switchIntf->maxBandwidth());
}

TEST_F(TerminusTest, interfaceAddedEntityAndAssociationConflictCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000161");
    Terminus terminus(0x61, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.initialized = true;

    auto rawBus = sdbusplus::bus::new_default();
    pldm::dbus::PropertyMap properties;
    pldm::dbus::InterfaceMap interfaces;
    interfaces.emplace(std::string(entityInterfaces.begin()->second),
                       properties);
    auto msg = rawBus.new_method_call("org.test",
                                      "/xyz/openbmc_project/inventory/test",
                                      "org.test.Interface", "Method");
    msg.append(sdbusplus::object_path("/xyz/openbmc_project/inventory/test"),
               interfaces);
    sealAndRewind(msg);
    terminus.refreshAssociationsTaskHandle.reset();
    EXPECT_NO_THROW(terminus.interfaceAdded(msg));
    EXPECT_TRUE(terminus.refreshAssociationsTaskHandle.has_value());

    auto entityAssociationPdr = makeEntityAssociationPdr();
    terminus.parseEntityAssociationPDR(entityAssociationPdr);
    auto conflictingPdr = makeEntityAssociationPdr();
    auto* conflict = reinterpret_cast<pldm_pdr_entity_association*>(
        conflictingPdr.data() + sizeof(pldm_pdr_hdr));
    conflict->container.entity_type =
        static_cast<uint16_t>(conflict->container.entity_type + 1);
    terminus.parseEntityAssociationPDR(conflictingPdr);
    auto& entityTree = InventoryManager::get().entityTree(terminus.getTid());
    EXPECT_EQ(1, std::distance(entityTree.begin(), entityTree.end()));

    waitForRefreshAssociationsTask(terminus);
}

TEST_F(TerminusTest, auxiliaryNameFallbackCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000163");
    Terminus terminus(0x63, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("TerminusAux");

    pldm::platform_mc::AuxiliaryNames nonEnglishSensorNames{
        {{"fr", "Capteur"}}};
    terminus.sensorAuxiliaryNamesTbl.emplace_back(
        std::make_shared<SensorAuxiliaryNames>(0x903, 1,
                                               nonEnglishSensorNames));
    EXPECT_FALSE(terminus.getAuxNameForNumericSensor(0x903).has_value());

    auto stateInfo = makeSimpleStateSetInfo();
    terminus.addStateSensor(0x903, stateInfo);
    ASSERT_EQ(1u, terminus.stateSensors.size());
    ASSERT_EQ(1u, terminus.stateSensors[0]->stateSets.size());

    pldm::platform_mc::AuxiliaryNames multiCompositeSensorNames{
        {{"en", "FirstComposite"}}, {{"en", "SecondComposite"}}};
    terminus.sensorAuxiliaryNamesTbl.emplace_back(
        std::make_shared<SensorAuxiliaryNames>(0x904, 2,
                                               multiCompositeSensorNames));
    EXPECT_FALSE(terminus.getAuxNameForNumericSensor(0x904).has_value());

    auto numericPdr = makeNumericSensorValuePdrStruct(0x904);
    terminus.addNumericSensor(numericPdr);
    ASSERT_EQ(1u, terminus.numericSensors.size());
    EXPECT_NE(std::string::npos,
              terminus.numericSensors.back()->getSensorName().find(
                  "TerminusAux_PLDM_Sensor_2308"));

    std::vector<std::vector<std::pair<NameLanguageTag, EffecterName>>>
        nonEnglishEffecterNames{{{{"fr", "Commande"}}}};
    terminus.effecterAuxiliaryNamesTbl.emplace_back(
        std::make_shared<EffecterAuxiliaryNames>(0x905, 1,
                                                 nonEnglishEffecterNames));
    auto numericEffecterPdr = makeNumericEffecterValuePdrStruct(0x905);
    numericEffecterPdr->effecter_auxiliary_names = true;
    terminus.addNumericEffecter(numericEffecterPdr);
    ASSERT_EQ(1u, terminus.numericEffecters.size());
    EXPECT_NE(std::string::npos, terminus.numericEffecters.back()->path.find(
                                     "TerminusAux_PLDM_Effecter_2309"));

    terminus.effecterAuxiliaryNamesTbl.emplace_back(
        std::make_shared<EffecterAuxiliaryNames>(0x906, 1,
                                                 nonEnglishEffecterNames));
    terminus.addStateEffecter(
        0x906, makeSingleStateSetInfo(PLDM_ENTITY_SYS_BOARD,
                                      PLDM_STATESET_ID_BOOT_REQUEST));
    ASSERT_EQ(1u, terminus.stateEffecters.size());
    ASSERT_EQ(1u, terminus.stateEffecters.back()->stateSets.size());
}

TEST_F(TerminusTest, addNumericSensorOverwriteAndEventInfoCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000169");
    Terminus terminus(0x69, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("TerminusAdd");
    systemInventoryPath() =
        "/xyz/openbmc_project/inventory/system/chassis/chassis69";

    pldm::platform_mc::AuxiliaryNames overwriteNames{
        {{"en", "ExplicitNumeric"}}};
    terminus.sensorAuxNameOverwriteTbl[0xA10] =
        std::make_tuple(overwriteNames, systemInventoryPath());
#ifdef OEM_NVIDIA
    terminus.sensorEventInfoOverwriteTbl[0xA10] =
        std::make_shared<pldm::utils::SensorEventInfo>(
            "CPU69", std::unordered_map<std::string, std::string>{
                         {"PLDM_SENSOR_UPPERCRITICAL", "EID69"}});
#endif

    auto overwritePdr = makeNumericSensorValuePdrStruct(0xA10);
    terminus.addNumericSensor(overwritePdr);
    ASSERT_EQ(1u, terminus.numericSensors.size());
    EXPECT_NE(std::string::npos,
              terminus.numericSensors.back()->getSensorName().find(
                  "ExplicitNumeric"));
    EXPECT_EQ(std::string::npos,
              terminus.numericSensors.back()->getSensorName().find(
                  "TerminusAdd_ExplicitNumeric"));
#ifdef OEM_NVIDIA
    ASSERT_NE(nullptr, terminus.numericSensors.back()->getSensorEventInfo());
    EXPECT_EQ("CPU69", terminus.numericSensors.back()
                           ->getSensorEventInfo()
                           ->impactedComponent);
#endif

    pldm::platform_mc::AuxiliaryNames pdrNames{{{"en", "PdrNumeric"}}};
    terminus.sensorAuxiliaryNamesTbl.emplace_back(
        std::make_shared<SensorAuxiliaryNames>(0xA11, 1, pdrNames));
    auto pdrSensor = makeNumericSensorValuePdrStruct(0xA11);
    terminus.addNumericSensor(pdrSensor);
    ASSERT_EQ(2u, terminus.numericSensors.size());
    EXPECT_NE(std::string::npos,
              terminus.numericSensors.back()->getSensorName().find(
                  "TerminusAdd_PdrNumeric"));
}

TEST_F(TerminusTest, energyCountAndNumericEffecterAuxBranchCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000016A");
    Terminus terminus(0x6A, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("TerminusEnergy");
    systemInventoryPath() =
        "/xyz/openbmc_project/inventory/system/chassis/chassis6A";

    pldm::platform_mc::AuxiliaryNames energyAuxNames{{{"en", "EnergyAux"}}};
    terminus.sensorAuxiliaryNamesTbl.emplace_back(
        std::make_shared<SensorAuxiliaryNames>(0xA20, 1, energyAuxNames));

    auto oemEnergyPdr = makeNvidiaEnergyCountOemPdr(0xA20);
    auto* oem = reinterpret_cast<pldm_oem_pdr*>(oemEnergyPdr.data());
    auto* energy =
        reinterpret_cast<pldm_oem_energycount_numeric_sensor_value_pdr*>(
            oem->vendor_specific_data);
    energy->sensor_auxiliary_names_pdr = true;
    terminus.pdrs.emplace_back(std::move(oemEnergyPdr));

    ASSERT_TRUE(terminus.parsePDRs());
    ASSERT_EQ(1u, terminus.numericSensors.size());
    EXPECT_NE(
        std::string::npos,
        terminus.numericSensors.back()->getSensorName().find("EnergyAux"));

    auto missingAuxPdr = makeNumericEffecterValuePdrStruct(0xA21);
    missingAuxPdr->effecter_auxiliary_names = true;
    terminus.addNumericEffecter(missingAuxPdr);
    ASSERT_EQ(1u, terminus.numericEffecters.size());
    EXPECT_NE(std::string::npos, terminus.numericEffecters.back()->path.find(
                                     "TerminusEnergy_PLDM_Effecter_"));

    std::vector<std::vector<std::pair<NameLanguageTag, EffecterName>>>
        mismatchedEffecterNames{{{{"en", "FirstEffecter"}}},
                                {{{"en", "SecondEffecter"}}}};
    terminus.effecterAuxiliaryNamesTbl.emplace_back(
        std::make_shared<EffecterAuxiliaryNames>(0xA22, 2,
                                                 mismatchedEffecterNames));
    auto mismatchedAuxPdr = makeNumericEffecterValuePdrStruct(0xA22);
    mismatchedAuxPdr->effecter_auxiliary_names = true;
    terminus.addNumericEffecter(mismatchedAuxPdr);
    ASSERT_EQ(2u, terminus.numericEffecters.size());
    EXPECT_NE(std::string::npos, terminus.numericEffecters.back()->path.find(
                                     "TerminusEnergy_PLDM_Effecter_"));
}

TEST_F(TerminusTest, energyCountWithoutAuxiliaryNameCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000198");
    Terminus terminus(0x98, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("TerminusEnergyDefault");
    systemInventoryPath() =
        "/xyz/openbmc_project/inventory/system/chassis/chassis98";

    terminus.pdrs.emplace_back(
        makeNvidiaEnergyCountOemPdr(static_cast<uint16_t>(0xA23)));

    ASSERT_TRUE(terminus.parsePDRs());
    ASSERT_EQ(1u, terminus.numericSensors.size());
    EXPECT_EQ("PLDM_Sensor_2595_152",
              terminus.numericSensors.back()->getSensorName());
}

TEST_F(TerminusTest, parsePdrsZeroCountAuxiliaryNameIntegrationCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000199");
    Terminus terminus(0x99, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("TerminusZeroCount");
    systemInventoryPath() =
        "/xyz/openbmc_project/inventory/system/chassis/chassis99";

    constexpr uint16_t sensorId = 0xA24;
    constexpr uint16_t effecterId = 0xA25;
    terminus.pdrs.emplace_back(makeZeroCountSensorAuxNamePdr(sensorId));
    terminus.pdrs.emplace_back(makeZeroCountEffecterAuxNamePdr(effecterId));
    terminus.pdrs.emplace_back(makeStateSensorPdr(
        sensorId, PLDM_ENTITY_SYS_BOARD, PLDM_STATESET_ID_HEALTHSTATE, true));
    terminus.pdrs.emplace_back(makeNumericEffecterPdr(effecterId, true));

    ASSERT_TRUE(terminus.parsePDRs());
    ASSERT_EQ(1u, terminus.stateSensors.size());
    ASSERT_EQ(1u, terminus.numericEffecters.size());
    ASSERT_NE(nullptr, terminus.getSensorAuxiliaryNames(sensorId));
    ASSERT_NE(nullptr, terminus.getEffecterAuxiliaryNames(effecterId));
    EXPECT_EQ(0u, std::get<1>(*terminus.getSensorAuxiliaryNames(sensorId)));
    EXPECT_EQ(0u, std::get<1>(*terminus.getEffecterAuxiliaryNames(effecterId)));
    EXPECT_FALSE(terminus.getAuxNameForNumericSensor(sensorId).has_value());
    EXPECT_NE(std::string::npos, terminus.numericEffecters.back()->path.find(
                                     "TerminusZeroCount_PLDM_Effecter_"));
}

TEST_F(TerminusTest, addStateSensorAndEffecterOverwriteCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000016B");
    Terminus terminus(0x6B, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("TerminusStateAdd");
    systemInventoryPath() =
        "/xyz/openbmc_project/inventory/system/chassis/chassis6B";

    auto healthInfo = makeSingleStateSetInfo(PLDM_ENTITY_SYS_BOARD,
                                             PLDM_STATESET_ID_HEALTHSTATE);
    auto bootInfo = makeSingleStateSetInfo(PLDM_ENTITY_SYS_BOARD,
                                           PLDM_STATESET_ID_BOOT_REQUEST);

    pldm::platform_mc::AuxiliaryNames overwriteStateNames{
        {{"en", "ExplicitState"}}};
    terminus.sensorAuxNameOverwriteTbl[0xA30] =
        std::make_tuple(overwriteStateNames, systemInventoryPath());
#ifdef OEM_NVIDIA
    terminus.sensorEventInfoOverwriteTbl[0xA30] =
        std::make_shared<pldm::utils::SensorEventInfo>(
            "CPU6B", std::unordered_map<std::string, std::string>{
                         {"LinkDown", "EID6B"}});
#endif
    terminus.addStateSensor(0xA30, healthInfo);
    ASSERT_EQ(1u, terminus.stateSensors.size());
#ifdef OEM_NVIDIA
    ASSERT_NE(nullptr, terminus.stateSensors.back()->getSensorEventInfo());
    EXPECT_EQ(
        "CPU6B",
        terminus.stateSensors.back()->getSensorEventInfo()->impactedComponent);
#endif

    pldm::platform_mc::AuxiliaryNames pdrStateNames{{{"en", "PdrState"}}};
    terminus.sensorAuxiliaryNamesTbl.emplace_back(
        std::make_shared<SensorAuxiliaryNames>(0xA31, 1, pdrStateNames));
    terminus.addStateSensor(0xA31, healthInfo);
    ASSERT_EQ(2u, terminus.stateSensors.size());

    std::vector<std::vector<std::pair<NameLanguageTag, EffecterName>>>
        effecterNames{{{{"en", "ResetReq"}}}};
    terminus.effecterAuxiliaryNamesTbl.emplace_back(
        std::make_shared<EffecterAuxiliaryNames>(0xA32, 1, effecterNames));
    terminus.addStateEffecter(0xA32, bootInfo);
    ASSERT_EQ(1u, terminus.stateEffecters.size());

    std::string emptyNameUuid("00000000-0000-0000-0000-00000000016C");
    Terminus emptyNameTerminus(0x6C, 1 << PLDM_BASE | 1 << PLDM_PLATFORM,
                               emptyNameUuid, terminusManager);
    systemInventoryPath() =
        "/xyz/openbmc_project/inventory/system/chassis/chassis6C";
    emptyNameTerminus.sensorAuxiliaryNamesTbl.emplace_back(
        std::make_shared<SensorAuxiliaryNames>(0xA33, 1, pdrStateNames));
    emptyNameTerminus.addStateSensor(0xA33, healthInfo);
    ASSERT_EQ(1u, emptyNameTerminus.stateSensors.size());

    emptyNameTerminus.effecterAuxiliaryNamesTbl.emplace_back(
        std::make_shared<EffecterAuxiliaryNames>(0xA34, 1, effecterNames));
    emptyNameTerminus.addStateEffecter(0xA34, bootInfo);
    ASSERT_EQ(1u, emptyNameTerminus.stateEffecters.size());
}

TEST_F(TerminusTest, addNumericSensorDuplicatePathExceptionCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000016E");
    Terminus terminus(0x6E, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    systemInventoryPath() =
        "/xyz/openbmc_project/inventory/system/chassis/chassis6E";

    auto pdr = makeNumericSensorValuePdrStruct(0xA35);
    terminus.addNumericSensor(pdr);
    ASSERT_EQ(1u, terminus.numericSensors.size());

    terminus.addNumericSensor(pdr);
    EXPECT_EQ(1u, terminus.numericSensors.size());
}

TEST_F(TerminusTest, addNumericSensorAuxNameCollisionCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000016F");
    Terminus terminus(0x6F, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    systemInventoryPath() =
        "/xyz/openbmc_project/inventory/system/chassis/chassis6F";

    pldm::platform_mc::AuxiliaryNames collidingAuxNames{
        {{"en", "CollidingNumeric"}}};
    terminus.sensorAuxNameOverwriteTbl[0xA36] =
        std::make_tuple(collidingAuxNames, systemInventoryPath());
    terminus.sensorAuxNameOverwriteTbl[0xA37] =
        std::make_tuple(collidingAuxNames, systemInventoryPath());

    terminus.addNumericSensor(makeNumericSensorValuePdrStruct(0xA36));
    ASSERT_EQ(1u, terminus.numericSensors.size());

    terminus.addNumericSensor(makeNumericSensorValuePdrStruct(0xA37));
    EXPECT_EQ(1u, terminus.numericSensors.size());
}

#ifdef OEM_NVIDIA
TEST_F(TerminusTest, addOemEnergyCountNumericSensorDuplicatePathCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000170");
    Terminus terminus(0x70, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    systemInventoryPath() =
        "/xyz/openbmc_project/inventory/system/chassis/chassis70";

    auto rawPdr = makeNvidiaEnergyCountOemPdr(0xA38);
    auto* oemPdr = reinterpret_cast<pldm_oem_pdr*>(rawPdr.data());
    auto* parsed =
        reinterpret_cast<pldm_oem_energycount_numeric_sensor_value_pdr*>(
            oemPdr->vendor_specific_data);
    auto pdr = std::make_shared<pldm_oem_energycount_numeric_sensor_value_pdr>(
        *parsed);

    terminus.addOEMEnergyCountNumericSensor(pdr);
    ASSERT_EQ(1u, terminus.numericSensors.size());

    terminus.addOEMEnergyCountNumericSensor(pdr);
    EXPECT_EQ(1u, terminus.numericSensors.size());
}
#endif

TEST_F(TerminusTest, addStateSensorDuplicatePathExceptionCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000171");
    Terminus terminus(0x71, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    systemInventoryPath() =
        "/xyz/openbmc_project/inventory/system/chassis/chassis71";

    auto healthInfo = makeSingleStateSetInfo(PLDM_ENTITY_SYS_BOARD,
                                             PLDM_STATESET_ID_HEALTHSTATE);
    terminus.addStateSensor(0xA39, healthInfo);
    ASSERT_EQ(1u, terminus.stateSensors.size());

    terminus.addStateSensor(0xA39, healthInfo);
    EXPECT_EQ(1u, terminus.stateSensors.size());
}

TEST_F(TerminusTest, addStateEffecterDuplicatePathExceptionCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000172");
    Terminus terminus(0x72, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    systemInventoryPath() =
        "/xyz/openbmc_project/inventory/system/chassis/chassis72";

    auto bootInfo = makeSingleStateSetInfo(PLDM_ENTITY_SYS_BOARD,
                                           PLDM_STATESET_ID_BOOT_REQUEST);
    terminus.addStateEffecter(0xA3A, bootInfo);
    ASSERT_EQ(1u, terminus.stateEffecters.size());

    terminus.addStateEffecter(0xA3A, bootInfo);
    EXPECT_EQ(1u, terminus.stateEffecters.size());
}

TEST_F(TerminusTest, auxiliaryNameEmptyVectorCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000016D");
    Terminus terminus(0x6D, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    pldm::platform_mc::AuxiliaryNames emptySensorNames{};
    terminus.sensorAuxiliaryNamesTbl.emplace_back(
        std::make_shared<SensorAuxiliaryNames>(0xA40, 1, emptySensorNames));
    EXPECT_FALSE(terminus.getAuxNameForNumericSensor(0xA40).has_value());
}

TEST_F(TerminusTest, auxiliaryNameEmptyCompositeCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000175");
    Terminus terminus(0x75, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("TerminusEmptyAux");
    systemInventoryPath() =
        "/xyz/openbmc_project/inventory/system/chassis/chassis75";

    std::vector<std::vector<std::pair<NameLanguageTag, EffecterName>>>
        emptyEffecterNames;
    terminus.effecterAuxiliaryNamesTbl.emplace_back(
        std::make_shared<EffecterAuxiliaryNames>(0xA50, 1, emptyEffecterNames));

    auto numericEffecterPdr = makeNumericEffecterValuePdrStruct(0xA50);
    numericEffecterPdr->effecter_auxiliary_names = true;
    terminus.addNumericEffecter(numericEffecterPdr);
    ASSERT_EQ(1u, terminus.numericEffecters.size());
    EXPECT_NE(std::string::npos,
              terminus.numericEffecters.back()->path.find(
                  "TerminusEmptyAux_PLDM_Effecter_2640_117"));

    auto bootInfo = makeSingleStateSetInfo(PLDM_ENTITY_SYS_BOARD,
                                           PLDM_STATESET_ID_BOOT_REQUEST);
    terminus.effecterAuxiliaryNamesTbl.emplace_back(
        std::make_shared<EffecterAuxiliaryNames>(0xA51, 1, emptyEffecterNames));
    terminus.addStateEffecter(0xA51, bootInfo);
    ASSERT_EQ(1u, terminus.stateEffecters.size());
}

TEST_F(TerminusTest, addStateSensorInnerEmptyCompositeCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000176");
    Terminus terminus(0x76, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("TerminusInnerEmptySensor");
    systemInventoryPath() =
        "/xyz/openbmc_project/inventory/system/chassis/chassis76";

    pldm::platform_mc::AuxiliaryNames sensorNames{{}};
    terminus.sensorAuxiliaryNamesTbl.emplace_back(
        std::make_shared<SensorAuxiliaryNames>(0xA60, 1, sensorNames));

    auto healthInfo = makeSingleStateSetInfo(PLDM_ENTITY_SYS_BOARD,
                                             PLDM_STATESET_ID_HEALTHSTATE);
    terminus.addStateSensor(0xA60, healthInfo);
    ASSERT_EQ(1u, terminus.stateSensors.size());
    ASSERT_EQ(1u, terminus.stateSensors.back()->stateSets.size());
    EXPECT_NE(nullptr, terminus.stateSensors.back()->stateSets.front().get());
}

TEST_F(TerminusTest, addStateEffecterInnerEmptyCompositeCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000177");
    Terminus terminus(0x77, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("TerminusInnerEmptyEffecter");
    systemInventoryPath() =
        "/xyz/openbmc_project/inventory/system/chassis/chassis77";

    std::vector<std::vector<std::pair<NameLanguageTag, EffecterName>>>
        effecterNames{{}};
    terminus.effecterAuxiliaryNamesTbl.emplace_back(
        std::make_shared<EffecterAuxiliaryNames>(0xA61, 1, effecterNames));

    auto bootInfo = makeSingleStateSetInfo(PLDM_ENTITY_SYS_BOARD,
                                           PLDM_STATESET_ID_BOOT_REQUEST);
    terminus.addStateEffecter(0xA61, bootInfo);
    ASSERT_EQ(1u, terminus.stateEffecters.size());
    ASSERT_EQ(1u, terminus.stateEffecters.back()->stateSets.size());
    EXPECT_NE(nullptr, terminus.stateEffecters.back()->stateSets.front().get());
}

TEST_F(TerminusTest, addStateSensorTerminusNameEmptyCompositePrependedCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000179");
    Terminus terminus(0x79, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("TerminusPrependedSensor");
    systemInventoryPath() =
        "/xyz/openbmc_project/inventory/system/chassis/chassis79";

    pldm::platform_mc::AuxiliaryNames sensorNames{{}};
    terminus.sensorAuxiliaryNamesTbl.emplace_back(
        std::make_shared<SensorAuxiliaryNames>(0xA64, 1, sensorNames));

    auto healthInfo = makeSingleStateSetInfo(PLDM_ENTITY_SYS_BOARD,
                                             PLDM_STATESET_ID_HEALTHSTATE);
    terminus.addStateSensor(0xA64, healthInfo);

    ASSERT_EQ(1u, terminus.stateSensors.size());
    ASSERT_EQ(1u, terminus.stateSensors.back()->stateSets.size());
    EXPECT_NE(nullptr, terminus.stateSensors.back()->stateSets.front().get());
}

TEST_F(TerminusTest,
       addStateEffecterTerminusNameEmptyCompositePrependedCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000017A");
    Terminus terminus(0x7A, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("TerminusPrependedEffecter");
    systemInventoryPath() =
        "/xyz/openbmc_project/inventory/system/chassis/chassis7A";

    std::vector<std::vector<std::pair<NameLanguageTag, EffecterName>>>
        effecterNames{{}};
    terminus.effecterAuxiliaryNamesTbl.emplace_back(
        std::make_shared<EffecterAuxiliaryNames>(0xA65, 1, effecterNames));

    auto bootInfo = makeSingleStateSetInfo(PLDM_ENTITY_SYS_BOARD,
                                           PLDM_STATESET_ID_BOOT_REQUEST);
    terminus.addStateEffecter(0xA65, bootInfo);

    ASSERT_EQ(1u, terminus.stateEffecters.size());
    ASSERT_EQ(1u, terminus.stateEffecters.back()->stateSets.size());
    EXPECT_NE(nullptr, terminus.stateEffecters.back()->stateSets.front().get());
}

TEST_F(TerminusTest, addStateSensorAndEffecterMultiCompositeCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000178");
    Terminus terminus(0x78, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("TerminusComposite");
    systemInventoryPath() =
        "/xyz/openbmc_project/inventory/system/chassis/chassis78";

    pldm::platform_mc::AuxiliaryNames sensorNames{{{"en", "Port0"}},
                                                  {{"en", "Port1"}}};
    terminus.sensorAuxiliaryNamesTbl.emplace_back(
        std::make_shared<SensorAuxiliaryNames>(0xA62, 2, sensorNames));

    std::vector<StateSetData> linkStates{
        std::make_tuple(static_cast<uint16_t>(PLDM_STATESET_ID_LINKSTATE),
                        PossibleStates{PLDM_STATESET_LINK_STATE_CONNECTED,
                                       PLDM_STATESET_LINK_STATE_DISCONNECTED}),
        std::make_tuple(static_cast<uint16_t>(PLDM_STATESET_ID_LINKSTATE),
                        PossibleStates{PLDM_STATESET_LINK_STATE_CONNECTED,
                                       PLDM_STATESET_LINK_STATE_DISCONNECTED})};
    StateSetInfo linkInfo =
        std::make_tuple(EntityInfo{1, PLDM_ENTITY_ETHERNET, 1}, linkStates);
    terminus.addStateSensor(0xA62, linkInfo);
    ASSERT_EQ(1u, terminus.stateSensors.size());
    EXPECT_EQ(2u, terminus.stateSensors.back()->stateSets.size());

    std::vector<std::vector<std::pair<NameLanguageTag, EffecterName>>>
        effecterNames{{{{"en", "Reset0"}}}, {{{"en", "Reset1"}}}};
    terminus.effecterAuxiliaryNamesTbl.emplace_back(
        std::make_shared<EffecterAuxiliaryNames>(0xA63, 2, effecterNames));

    std::vector<StateSetData> bootStates{
        std::make_tuple(static_cast<uint16_t>(PLDM_STATESET_ID_BOOT_REQUEST),
                        PossibleStates{0, 1, 2}),
        std::make_tuple(static_cast<uint16_t>(PLDM_STATESET_ID_BOOT_REQUEST),
                        PossibleStates{0, 1, 2})};
    StateSetInfo bootInfo =
        std::make_tuple(EntityInfo{1, PLDM_ENTITY_SYS_BOARD, 1}, bootStates);
    terminus.addStateEffecter(0xA63, bootInfo);
    ASSERT_EQ(1u, terminus.stateEffecters.size());
    EXPECT_EQ(2u, terminus.stateEffecters.back()->stateSets.size());
}

TEST_F(TerminusTest, entityAssociationLookupMissCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000016F");
    Terminus terminus(0x6F, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    auto associationPdr = makeEntityAssociationPdr();
    terminus.parseEntityAssociationPDR(associationPdr);

    auto duplicateAssociationPdr = makeEntityAssociationPdr();
    auto* duplicateAssociation = reinterpret_cast<pldm_pdr_entity_association*>(
        duplicateAssociationPdr.data() + sizeof(pldm_pdr_hdr));
    duplicateAssociation->children[0].entity_instance_num = 2;
    terminus.parseEntityAssociationPDR(duplicateAssociationPdr);

    auto& entityTree = InventoryManager::get().entityTree(terminus.getTid());
    ASSERT_EQ(1, std::distance(entityTree.begin(), entityTree.end()));
    EXPECT_EQ(2u, entityTree.begin()->second.children.size());

    pldm::platform_mc::AuxiliaryNames sensorNames{{{"en", "Sensor6F"}}};
    terminus.sensorAuxiliaryNamesTbl.emplace_back(
        std::make_shared<SensorAuxiliaryNames>(0xB10, 1, sensorNames));
    EXPECT_EQ(nullptr, terminus.getSensorAuxiliaryNames(0xB11));

    std::vector<std::vector<std::pair<NameLanguageTag, EffecterName>>>
        effecterNames{{{{"en", "Effecter6F"}}}};
    terminus.effecterAuxiliaryNamesTbl.emplace_back(
        std::make_shared<EffecterAuxiliaryNames>(0xB20, 1, effecterNames));
    EXPECT_EQ(nullptr, terminus.getEffecterAuxiliaryNames(0xB21));
}

TEST_F(TerminusTest, inventoryOverwritePathGuardCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000170");
    Terminus terminus(0x70, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    pldm::platform_mc::AuxiliaryNames overwriteNames{{{"en", "ExplicitPath"}}};
    terminus.sensorAuxNameOverwriteTbl[0xB30] =
        std::make_tuple(overwriteNames, "/not/an/inventory/path");
    EXPECT_EQ(std::nullopt, terminus.getInventoryPath(0xB30));

    terminus.sensorAuxNameOverwriteTbl[0xB31] = std::make_tuple(
        overwriteNames, "/xyz/openbmc_project/inventory/system/chassis/"
                        "chassis70/cpu0");
    ASSERT_TRUE(terminus.getInventoryPath(0xB31).has_value());
    EXPECT_EQ("/xyz/openbmc_project/inventory/system/chassis/chassis70/cpu0",
              terminus.getInventoryPath(0xB31).value());
}

TEST_F(TerminusTest, interfaceAddedBreakAndEmptyOfflineCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000171");
    Terminus terminus(0x71, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.initialized = true;

    auto rawBus = sdbusplus::bus::new_default();
    pldm::dbus::InterfaceMap interfaces;
    interfaces.emplace(std::string(overallSystemInterface),
                       pldm::dbus::PropertyMap{});
    auto msg = rawBus.new_method_call("org.test",
                                      "/xyz/openbmc_project/inventory/system",
                                      "org.test.Interface", "Method");
    msg.append(sdbusplus::object_path("/xyz/openbmc_project/inventory/system"),
               interfaces);
    sealAndRewind(msg);

    terminus.interfaceAdded(msg);
    EXPECT_TRUE(terminus.refreshAssociationsTaskHandle.has_value());

    std::string emptyUuid("00000000-0000-0000-0000-000000000172");
    Terminus emptyTerminus(0x72, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, emptyUuid,
                           terminusManager);
    emptyTerminus.setOffline();
    EXPECT_FALSE(emptyTerminus.resumed);

    waitForRefreshAssociationsTask(terminus);
}

TEST_F(TerminusTest, interfaceAddedEntityInterfaceCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000179");
    Terminus terminus(0x79, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.initialized = true;

    auto rawBus = sdbusplus::bus::new_default();
    pldm::dbus::InterfaceMap interfaces;
    interfaces.emplace(std::string(entityInterfaces.begin()->second),
                       pldm::dbus::PropertyMap{});
    auto msg = rawBus.new_method_call(
        "org.test", "/xyz/openbmc_project/inventory/system/chassis/chassis79",
        "org.test.Interface", "Method");
    msg.append(sdbusplus::object_path(
                   "/xyz/openbmc_project/inventory/system/chassis/chassis79"),
               interfaces);
    sealAndRewind(msg);

    EXPECT_NO_THROW(terminus.interfaceAdded(msg));
    EXPECT_TRUE(terminus.refreshAssociationsTaskHandle.has_value());

    waitForRefreshAssociationsTask(terminus);
}

TEST_F(TerminusTest, interfaceAddedEntityInterfaceCompletedHandleCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000017A");
    Terminus terminus(0x7A, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.initialized = true;
    terminus.refreshAssociationsTaskHandle.emplace();
    terminus.refreshAssociationsTaskHandle->second.emplace(PLDM_SUCCESS);

    auto rawBus = sdbusplus::bus::new_default();
    pldm::dbus::InterfaceMap interfaces;
    interfaces.emplace(std::string(entityInterfaces.begin()->second),
                       pldm::dbus::PropertyMap{});
    auto msg = rawBus.new_method_call(
        "org.test", "/xyz/openbmc_project/inventory/system/chassis/chassis7A",
        "org.test.Interface", "Method");
    msg.append(sdbusplus::object_path(
                   "/xyz/openbmc_project/inventory/system/chassis/chassis7A"),
               interfaces);
    sealAndRewind(msg);

    EXPECT_NO_THROW(terminus.interfaceAdded(msg));
    ASSERT_TRUE(terminus.refreshAssociationsTaskHandle.has_value());

    waitForRefreshAssociationsTask(terminus);
}

TEST_F(TerminusTest, interfaceAddedEntityInterfaceInProgressHandleCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000017B");
    Terminus terminus(0x7B, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.initialized = true;
    terminus.refreshAssociationsTaskHandle.emplace();

    auto rawBus = sdbusplus::bus::new_default();
    pldm::dbus::InterfaceMap interfaces;
    interfaces.emplace(std::string(entityInterfaces.begin()->second),
                       pldm::dbus::PropertyMap{});
    auto msg = rawBus.new_method_call(
        "org.test", "/xyz/openbmc_project/inventory/system/chassis/chassis7B",
        "org.test.Interface", "Method");
    msg.append(sdbusplus::object_path(
                   "/xyz/openbmc_project/inventory/system/chassis/chassis7B"),
               interfaces);
    sealAndRewind(msg);

    EXPECT_NO_THROW(terminus.interfaceAdded(msg));
    ASSERT_TRUE(terminus.refreshAssociationsTaskHandle.has_value());
    EXPECT_FALSE(terminus.refreshAssociationsTaskHandle->second.has_value());
}

TEST_F(TerminusTest, interfaceAddedDeviceRecordOnlyOfItsTerminus)
{
    using pldm::em_device::nvDeviceIntf;
    using pldm::em_device::pldmDeviceIntf;
    using Props = pldm::dbus::PropertyMap;

    std::string uuid("00000000-0000-0000-0000-000000000180");
    Terminus terminus(0x80, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    // The terminus is not initialized, so a signal it is interested in only
    // latches needRefresh.
    auto rawBus = sdbusplus::bus::new_default();
    auto interestedIn = [&](const std::string& intf, const Props& props) {
        terminus.needRefresh = false;
        const std::string path =
            "/xyz/openbmc_project/inventory/system/platform/Dev_180";
        pldm::dbus::InterfaceMap interfaces{{intf, props}};
        auto msg = rawBus.new_method_call("org.test", path.c_str(),
                                          "org.test.Interface", "Method");
        msg.append(sdbusplus::object_path(path), interfaces);
        sealAndRewind(msg);
        terminus.interfaceAdded(msg);
        EXPECT_FALSE(terminus.refreshAssociationsTaskHandle.has_value());
        return terminus.needRefresh;
    };
    auto nvDevice = [](const std::string& name, pldm::dbus::Value eid) {
        return Props{{"Name", name}, {"EID", std::move(eid)}};
    };
    const Props byEid = nvDevice("Dev_X", uint64_t{0x60});
    const Props byName{{"Name", std::string("Dev_180")}};
    const Props byTarget{{"Name", std::string("Record")},
                         {"MCTPTargetName", std::string("Dev_180")}};
    const Props byRecordName{{"Name", std::string("Dev_180_PLDM")}};

    // A terminus without an MCTP endpoint is named by no record.
    EXPECT_FALSE(interestedIn(nvDeviceIntf, byEid));
    EXPECT_FALSE(interestedIn(pldmDeviceIntf, byRecordName));

    pldm::MctpInfo mctpInfo(0x60, uuid, "usb", 1, std::string("Dev_180"),
                            "mctp-over-usb", std::nullopt);
    ASSERT_EQ(terminusManager.mapTid(mctpInfo, terminus.getTid()),
              terminus.getTid());

    // An NvDevice with the endpoint's EID or with its name; either is enough.
    // Its name may be another one: the endpoint's name is that of its MCTP
    // target record. Its EID may be another one: the device has an endpoint per
    // medium under its name.
    EXPECT_TRUE(
        interestedIn(nvDeviceIntf, nvDevice("Dev_180", uint64_t{0x60})));
    EXPECT_TRUE(interestedIn(nvDeviceIntf, byEid));
    EXPECT_TRUE(
        interestedIn(nvDeviceIntf, nvDevice("Dev_180", uint64_t{0x61})));
    EXPECT_TRUE(interestedIn(nvDeviceIntf, byName));
    EXPECT_TRUE(interestedIn(nvDeviceIntf, nvDevice("Dev_180", true)));
    EXPECT_TRUE(
        interestedIn(nvDeviceIntf, nvDevice("Dev_180", uint64_t{0x160})));
    // Neither: another EID, or an invalid one, and another name.
    EXPECT_FALSE(interestedIn(nvDeviceIntf, nvDevice("Dev_X", uint64_t{0x61})));
    EXPECT_FALSE(interestedIn(nvDeviceIntf, nvDevice("Dev_X", true)));
    EXPECT_FALSE(
        interestedIn(nvDeviceIntf, nvDevice("Dev_X", uint64_t{0x160})));
    EXPECT_FALSE(interestedIn(nvDeviceIntf, {{"EID", uint64_t{0x61}}}));
    // A PLDMDevice record by MCTPTargetName or by its "<name>_PLDM" Name.
    // The match by the device the chassis scan found is in
    // terminus_inventory_test; this terminus has not scanned.
    EXPECT_TRUE(interestedIn(pldmDeviceIntf, byTarget));
    EXPECT_TRUE(interestedIn(pldmDeviceIntf, byRecordName));
    EXPECT_FALSE(interestedIn(pldmDeviceIntf, byName));
    EXPECT_FALSE(interestedIn(pldmDeviceIntf,
                              {{"Name", std::string("Dev_181_PLDM")},
                               {"MCTPTargetName", std::string("Dev_181")}}));

    // An endpoint without a name: an NvDevice by its EID only, and a
    // PLDMDevice record only by the device the chassis scan found.
    terminusManager.unmapTid(terminus.getTid());
    std::get<4>(mctpInfo) = std::nullopt;
    ASSERT_EQ(terminusManager.mapTid(mctpInfo, terminus.getTid()),
              terminus.getTid());
    EXPECT_TRUE(interestedIn(nvDeviceIntf, byEid));
    // entity-manager publishes an EID as an integer, never as a string
    EXPECT_FALSE(
        interestedIn(nvDeviceIntf, nvDevice("Dev_X", std::string("0x60"))));
    EXPECT_FALSE(interestedIn(nvDeviceIntf, nvDevice("Dev_X", int64_t{-1})));
    EXPECT_FALSE(interestedIn(nvDeviceIntf, nvDevice("Dev_X", true)));
    EXPECT_FALSE(
        interestedIn(nvDeviceIntf, nvDevice("Dev_X", uint64_t{0x160})));
    EXPECT_FALSE(interestedIn(nvDeviceIntf, byName));
    EXPECT_FALSE(interestedIn(nvDeviceIntf, {{"Name", std::string("")}}));
    EXPECT_FALSE(interestedIn(pldmDeviceIntf, byTarget));
    EXPECT_FALSE(interestedIn(pldmDeviceIntf, byRecordName));

    // The inventory interfaces still need no match.
    EXPECT_TRUE(interestedIn("xyz.openbmc_project.Inventory.Item.Board", {}));
}

TEST_F(TerminusTest, interfaceAddedNvDeviceEidOfEveryPropertyType)
{
    using pldm::em_device::nvDeviceIntf;
    using Props = pldm::dbus::PropertyMap;

    std::string uuid("00000000-0000-0000-0000-000000000181");
    Terminus terminus(0x81, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    // An endpoint without a name: an NvDevice names it by its EID only.
    pldm::MctpInfo mctpInfo(0x62, uuid, "usb", 1, std::nullopt, "mctp-over-usb",
                            std::nullopt);
    ASSERT_EQ(terminusManager.mapTid(mctpInfo, terminus.getTid()),
              terminus.getTid());

    auto rawBus = sdbusplus::bus::new_default();
    auto namedByEid = [&](pldm::dbus::Value eid) {
        terminus.needRefresh = false;
        const std::string path =
            "/xyz/openbmc_project/inventory/system/platform/Dev_181";
        pldm::dbus::InterfaceMap interfaces{
            {nvDeviceIntf,
             Props{{"Name", std::string("Dev_X")}, {"EID", std::move(eid)}}}};
        auto msg = rawBus.new_method_call("org.test", path.c_str(),
                                          "org.test.Interface", "Method");
        msg.append(sdbusplus::object_path(path), interfaces);
        sealAndRewind(msg);
        terminus.interfaceAdded(msg);
        return terminus.needRefresh;
    };

    // The EID is a number of whatever integer type the record carries it
    // as.
    EXPECT_TRUE(namedByEid(uint8_t{0x62}));
    EXPECT_TRUE(namedByEid(int16_t{0x62}));
    EXPECT_TRUE(namedByEid(uint16_t{0x62}));
    EXPECT_TRUE(namedByEid(int32_t{0x62}));
    EXPECT_TRUE(namedByEid(uint32_t{0x62}));
    EXPECT_TRUE(namedByEid(int64_t{0x62}));
    // Another EID, a negative or too large one whose low byte is the
    // endpoint's EID (a value narrowed to a byte would match), a double, or
    // a value of an array type names no endpoint.
    EXPECT_FALSE(namedByEid(uint8_t{0x63}));
    EXPECT_FALSE(namedByEid(int16_t{-158}));
    EXPECT_FALSE(namedByEid(uint16_t{0x162}));
    EXPECT_FALSE(namedByEid(int32_t{-0xFF9E}));
    EXPECT_FALSE(namedByEid(uint32_t{0x10062}));
    EXPECT_FALSE(namedByEid(int64_t{0x100000062}));
    EXPECT_FALSE(namedByEid(98.0));
    EXPECT_FALSE(namedByEid(std::vector<uint8_t>{0x62}));
    EXPECT_FALSE(namedByEid(std::vector<uint64_t>{0x62}));
}

TEST_F(TerminusTest, interfaceAddedDuringInitLatchesRefreshCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000017C");
    Terminus terminus(0x7C, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    EXPECT_FALSE(terminus.initialized);

    auto rawBus = sdbusplus::bus::new_default();
    pldm::dbus::InterfaceMap interfaces;
    interfaces.emplace(std::string(entityInterfaces.begin()->second),
                       pldm::dbus::PropertyMap{});
    auto msg = rawBus.new_method_call(
        "org.test", "/xyz/openbmc_project/inventory/system/chassis/chassis7C",
        "org.test.Interface", "Method");
    msg.append(sdbusplus::object_path(
                   "/xyz/openbmc_project/inventory/system/chassis/chassis7C"),
               interfaces);
    sealAndRewind(msg);

    // Inventory published while the terminus is still initializing must
    // latch a deferred refresh so applyPendingRefresh() re-resolves gated
    // sensors right after init instead of dropping the signal.
    EXPECT_NO_THROW(terminus.interfaceAdded(msg));
    EXPECT_TRUE(terminus.needRefresh);
    EXPECT_FALSE(terminus.refreshAssociationsTaskHandle.has_value());

    // A non-interested interface during init must not latch a refresh.
    std::string quietUuid("00000000-0000-0000-0000-00000000017D");
    Terminus quietTerminus(0x7D, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, quietUuid,
                           terminusManager);
    pldm::dbus::InterfaceMap boringInterfaces;
    boringInterfaces.emplace("org.test.Uninteresting",
                             pldm::dbus::PropertyMap{});
    auto boringMsg = rawBus.new_method_call(
        "org.test", "/xyz/openbmc_project/inventory/system/chassis/chassis7D",
        "org.test.Interface", "Method");
    boringMsg.append(
        sdbusplus::object_path(
            "/xyz/openbmc_project/inventory/system/chassis/chassis7D"),
        boringInterfaces);
    sealAndRewind(boringMsg);
    EXPECT_NO_THROW(quietTerminus.interfaceAdded(boringMsg));
    EXPECT_FALSE(quietTerminus.needRefresh);
}

TEST_F(TerminusTest, setOfflineCollectionMatrixCoverage)
{
    std::string baseInventory =
        "/xyz/openbmc_project/inventory/system/chassis/chassis174";

    {
        std::string uuid("00000000-0000-0000-0000-000000000174");
        Terminus terminus(0x74, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                          terminusManager);
        auto numericPdr = makeNumericSensorValuePdrStruct(0x174);
        std::string sensorName{"offline_numeric_sensor"};
        auto numericSensor = std::make_shared<NumericSensor>(
            terminus.getTid(), false, numericPdr, sensorName, baseInventory,
            nullptr);
        terminus.numericSensors.emplace_back(numericSensor);

        terminus.setOffline();
        EXPECT_FALSE(terminus.resumed);
        EXPECT_TRUE(std::isnan(numericSensor->getReading()));
    }

    {
        std::string uuid("00000000-0000-0000-0000-000000000175");
        Terminus terminus(0x75, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                          terminusManager);
        auto effecterPdr = makeNumericEffecterValuePdrStruct(0x175);
        std::string effecterName{"offline_numeric_effecter"};
        auto numericEffecter = std::make_shared<NumericEffecter>(
            terminus.getTid(), false, effecterPdr, effecterName, baseInventory,
            terminusManager);
        terminus.numericEffecters.emplace_back(numericEffecter);

        EXPECT_NO_THROW(terminus.setOffline());
        EXPECT_FALSE(terminus.resumed);
    }

    {
        std::string uuid("00000000-0000-0000-0000-000000000176");
        Terminus terminus(0x76, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                          terminusManager);
        auto stateInfo = makeSimpleStateSetInfo();
        auto stateSensor = std::make_shared<StateSensor>(
            terminus.getTid(), false, 0x176, stateInfo, nullptr, baseInventory,
            nullptr);
        terminus.stateSensors.emplace_back(stateSensor);

        EXPECT_NO_THROW(terminus.setOffline());
        EXPECT_FALSE(terminus.resumed);
    }

    {
        std::string uuid("00000000-0000-0000-0000-000000000177");
        Terminus terminus(0x77, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                          terminusManager);
        auto stateInfo = makeSimpleStateSetInfo();
        auto stateEffecter = std::make_shared<StateEffecter>(
            terminus.getTid(), false, 0x177, stateInfo, nullptr, baseInventory,
            terminusManager);
        terminus.stateEffecters.emplace_back(stateEffecter);

        EXPECT_NO_THROW(terminus.setOffline());
        EXPECT_FALSE(terminus.resumed);
    }
}

TEST_F(TerminusTest, refreshAssociationsGuardCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000164");
    Terminus terminus(0x64, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.initialized = true;

    auto rawBus = sdbusplus::bus::new_default();
    pldm::dbus::InterfaceMap emptyInterfaces;
    auto msg = rawBus.new_method_call("org.test",
                                      "/xyz/openbmc_project/inventory/empty",
                                      "org.test.Interface", "Method");
    msg.append(sdbusplus::object_path("/xyz/openbmc_project/inventory/empty"),
               emptyInterfaces);
    sealAndRewind(msg);

    terminus.interfaceAdded(msg);
    EXPECT_FALSE(terminus.needRefresh);
    EXPECT_FALSE(terminus.refreshAssociationsTaskHandle.has_value());

    terminus.refreshAssociationsTaskHandle.emplace();
    EXPECT_NO_THROW(terminus.refreshAssociations());
    EXPECT_TRUE(terminus.refreshAssociationsTaskHandle.has_value());
    EXPECT_FALSE(terminus.refreshAssociationsTaskHandle->second.has_value());

    terminus.refreshAssociationsTaskHandle->second.emplace(PLDM_SUCCESS);
    terminus.needRefresh = false;
    EXPECT_NO_THROW(terminus.refreshAssociations());
    EXPECT_TRUE(terminus.refreshAssociationsTaskHandle.has_value());

    waitForRefreshAssociationsTask(terminus);
}

TEST_F(TerminusTest, refreshAssociationsTaskNeedRefreshCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000165");
    Terminus terminus(0x65, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.needRefresh = true;

    auto refreshRc = syncWaitWithDbusIo(terminus.refreshAssociationsTask());
    ASSERT_TRUE(refreshRc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*refreshRc));
    EXPECT_FALSE(terminus.needRefresh);
}

TEST_F(TerminusTest, nvidiaEnergyCountMatrixAndInitErrorCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000162");
    Terminus terminus(0x62, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis62"};

    const std::array<std::pair<uint16_t, uint8_t>, 4> energyPdrCases{{
        {0x920, PLDM_SENSOR_UNIT_WATTS},
        {0x921, PLDM_SENSOR_UNIT_COUNTS},
        {0x922, PLDM_SENSOR_UNIT_SECONDS},
        {0x923, 0xFF},
    }};
    for (const auto& [sensorId, baseUnit] : energyPdrCases)
    {
        auto pdr = makeNvidiaEnergyCountOemPdr(sensorId);
        auto* oem = reinterpret_cast<pldm_oem_pdr*>(pdr.data());
        auto* energy =
            reinterpret_cast<pldm_oem_energycount_numeric_sensor_value_pdr*>(
                oem->vendor_specific_data);
        energy->base_unit = baseUnit;
        terminus.pdrs.emplace_back(std::move(pdr));
    }

    auto mismatchedNumericEffecterPdr =
        makeNumericEffecterValuePdrStruct(0x730);
    auto powerCapNumericEffecterPdr = makeNumericEffecterValuePdrStruct(0x731);
    auto remoteDebugTimeoutPdr = makeNumericEffecterValuePdrStruct(0x732);
    auto staticPowerTemperaturePdr = makeNumericEffecterValuePdrStruct(0x733);
    auto staticPowerClockPdr = makeNumericEffecterValuePdrStruct(0x734);
    auto staticPowerPowerPdr = makeNumericEffecterValuePdrStruct(0x735);

    mismatchedNumericEffecterPdr->base_unit = PLDM_SENSOR_UNIT_NONE;
    mismatchedNumericEffecterPdr->entity_type = PLDM_ENTITY_PROC;
    powerCapNumericEffecterPdr->base_unit = PLDM_SENSOR_UNIT_WATTS;
    remoteDebugTimeoutPdr->base_unit = PLDM_SENSOR_UNIT_MINUTES;
    staticPowerTemperaturePdr->base_unit = PLDM_SENSOR_UNIT_DEGRESS_C;
    staticPowerClockPdr->base_unit = PLDM_SENSOR_UNIT_HERTZ;
    staticPowerPowerPdr->base_unit = PLDM_SENSOR_UNIT_WATTS;

    std::string mismatchedNumericEffecterName{"mismatch_effecter_62"};
    std::string powerCapNumericEffecterName{"power_cap_effecter_62"};
    std::string remoteDebugTimeoutName{"remote_debug_timeout_62"};
    std::string staticPowerTemperatureName{"static_power_temp_62"};
    std::string staticPowerClockName{"static_power_clock_62"};
    std::string staticPowerPowerName{"static_power_power_62"};

    auto mismatchedNumericEffecter = std::make_shared<NumericEffecter>(
        terminus.getTid(), false, mismatchedNumericEffecterPdr,
        mismatchedNumericEffecterName, associationPath, terminusManager);
    auto powerCapNumericEffecter = std::make_shared<NumericEffecter>(
        terminus.getTid(), false, powerCapNumericEffecterPdr,
        powerCapNumericEffecterName, associationPath, terminusManager);
    auto remoteDebugTimeoutEffecter = std::make_shared<NumericEffecter>(
        terminus.getTid(), false, remoteDebugTimeoutPdr, remoteDebugTimeoutName,
        associationPath, terminusManager);
    auto staticPowerTemperatureEffecter = std::make_shared<NumericEffecter>(
        terminus.getTid(), false, staticPowerTemperaturePdr,
        staticPowerTemperatureName, associationPath, terminusManager);
    auto staticPowerClockEffecter = std::make_shared<NumericEffecter>(
        terminus.getTid(), false, staticPowerClockPdr, staticPowerClockName,
        associationPath, terminusManager);
    auto staticPowerPowerEffecter = std::make_shared<NumericEffecter>(
        terminus.getTid(), false, staticPowerPowerPdr, staticPowerPowerName,
        associationPath, terminusManager);
    terminus.numericEffecters.emplace_back(mismatchedNumericEffecter);
    terminus.numericEffecters.emplace_back(powerCapNumericEffecter);
    terminus.numericEffecters.emplace_back(remoteDebugTimeoutEffecter);
    terminus.numericEffecters.emplace_back(staticPowerTemperatureEffecter);
    terminus.numericEffecters.emplace_back(staticPowerClockEffecter);
    terminus.numericEffecters.emplace_back(staticPowerPowerEffecter);

    auto nonDebugStateInfo = makeSingleStateSetInfo(
        PLDM_ENTITY_SYS_BOARD, PLDM_STATESET_ID_BOOT_REQUEST);
    auto mismatchedStateEffecter = std::make_shared<StateEffecter>(
        terminus.getTid(), false, 0x740, nonDebugStateInfo, nullptr,
        associationPath, terminusManager);
    auto storageStateEffecter = std::make_shared<StateEffecter>(
        terminus.getTid(), false, 0x741, nonDebugStateInfo, nullptr,
        associationPath, terminusManager);
    terminus.stateEffecters.emplace_back(mismatchedStateEffecter);
    terminus.stateEffecters.emplace_back(storageStateEffecter);

    auto nonDebugStateSensor = std::make_shared<StateSensor>(
        terminus.getTid(), false, 0x742, nonDebugStateInfo, nullptr,
        associationPath, nullptr);
    terminus.stateSensors.emplace_back(nonDebugStateSensor);

    nvidia::nvidia_oem_effecter_powercap_pdr powerCapPdr{};
    powerCapPdr.terminus_handle = 1;
    powerCapPdr.oem_pdr_type = static_cast<uint8_t>(
        nvidia::NvidiaOemPdrType::NVIDIA_OEM_PDR_TYPE_EFFECTER_POWERCAP);
    powerCapPdr.oem_effecter_powercap = static_cast<uint8_t>(
        nvidia::OemPowerCapPersistence::OEM_POWERCAP_TDP_NONVOLATILE);
    powerCapPdr.associated_effecterid = 0x7FF;

    nvidia::nvidia_oem_effecter_storage_pdr storagePdr{};
    storagePdr.terminus_handle = 1;
    storagePdr.oem_pdr_type = static_cast<uint8_t>(
        nvidia::NvidiaOemPdrType::NVIDIA_OEM_PDR_TYPE_EFFECTER_STORAGE);
    storagePdr.oem_effecter_storage = static_cast<uint8_t>(
        nvidia::OemStorageSecureState::OEM_STORAGE_SECURE_VARIABLE);
    storagePdr.associated_effecterid = 0x7FE;

    std::vector<uint8_t> tooSmallCommon(sizeof(nvidia::nvidia_oem_pdr) - 1, 0);
    auto truncatedStoragePdr = structToBytes(storagePdr);
    truncatedStoragePdr.resize(sizeof(nvidia::nvidia_oem_pdr));

    terminus.oemPdrs.emplace_back(nvidia::NvidiaIana,
                                  static_cast<OemRecordId>(1), tooSmallCommon);
    terminus.oemPdrs.emplace_back(nvidia::NvidiaIana,
                                  static_cast<OemRecordId>(2),
                                  structToBytes(powerCapPdr));
    terminus.oemPdrs.emplace_back(
        nvidia::NvidiaIana, static_cast<OemRecordId>(3), truncatedStoragePdr);
    terminus.oemPdrs.emplace_back(nvidia::NvidiaIana,
                                  static_cast<OemRecordId>(4),
                                  structToBytes(storagePdr));

    ASSERT_TRUE(terminus.parsePDRs());
    EXPECT_EQ(energyPdrCases.size(), terminus.numericSensors.size());

    nvidia::nvidiaInitTerminus(terminus);

    EXPECT_TRUE(powerCapNumericEffecter->oemIntfs.empty());
    EXPECT_TRUE(storageStateEffecter->oemIntfs.empty());
    EXPECT_TRUE(remoteDebugTimeoutEffecter->oemIntfs.empty());
    EXPECT_TRUE(staticPowerPowerEffecter->oemIntfs.empty());

    auto invalidEffecterPdr = makeNumericEffecterValuePdrStruct(0x7FF);
    invalidEffecterPdr->base_unit = 0xFF;
    terminus.addNumericEffecter(invalidEffecterPdr);
    EXPECT_EQ(6u, terminus.numericEffecters.size());
}

TEST_F(TerminusTest, sensorHeaderInlineCoverageFromTerminusTu)
{
    std::string uuid("00000000-0000-0000-0000-0000000000A8");
    Terminus terminus(0xA8, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    auto numericPdr = makeNumericSensorValuePdrStruct(0xA80);
    std::string numericName{"terminus_inline_numeric"};
    std::string numericInventoryPath{
        "/xyz/openbmc_project/inventory/system/chassis/terminus_inline"};
    auto numericEventInfo = std::make_shared<pldm::utils::SensorEventInfo>();
    numericEventInfo->impactedComponent = "SWITCH0";
    auto numericSensor = std::make_shared<NumericSensor>(
        terminus.getTid(), false, numericPdr, numericName, numericInventoryPath,
        numericEventInfo);

    EXPECT_FALSE(numericSensor->getSensorName().empty());
    EXPECT_FALSE(numericSensor->getSensorNameSpace().empty());
    EXPECT_EQ(numericSensor->getSensorEventInfo(), numericEventInfo);
    auto replacementNumericEventInfo =
        std::make_shared<pldm::utils::SensorEventInfo>();
    replacementNumericEventInfo->impactedComponent = "SWITCH1";
    numericSensor->updateSensorEventInfo(replacementNumericEventInfo);
    EXPECT_EQ(numericSensor->getSensorEventInfo(), replacementNumericEventInfo);
    numericSensor->setRefreshed(false);
    EXPECT_FALSE(numericSensor->isRefreshed());
    numericSensor->setRefreshed(true);
    EXPECT_TRUE(numericSensor->isRefreshed());
    numericSensor->setLastUpdatedTimeStamp(75);
    EXPECT_FALSE(numericSensor->needsUpdate(75));
    EXPECT_TRUE(
        numericSensor->needsUpdate(75 + numericSensor->refreshLimitInUsec + 1));

    std::string stateInventoryPath{
        "/xyz/openbmc_project/inventory/system/chassis/terminus_state"};
    auto stateEventInfo = std::make_shared<pldm::utils::SensorEventInfo>();
    stateEventInfo->impactedComponent = "DIMM0";
    auto stateSensor = std::make_shared<StateSensor>(
        terminus.getTid(), false, 0xA81, makeSimpleStateSetInfo(), nullptr,
        stateInventoryPath, stateEventInfo);

    EXPECT_TRUE(stateSensor->isDefaultInventoryAssociated());
    stateSensor->setInventoryPaths(
        {stateInventoryPath + "/module0", stateInventoryPath + "/module1"},
        false);
    EXPECT_FALSE(stateSensor->isDefaultInventoryAssociated());
    EXPECT_EQ(stateSensor->getAssociationEntityId(), "module1");
    EXPECT_EQ(stateSensor->getSensorEventInfo(), stateEventInfo);
    auto replacementStateEventInfo =
        std::make_shared<pldm::utils::SensorEventInfo>();
    replacementStateEventInfo->impactedComponent = "DIMM1";
    stateSensor->updateSensorEventInfo(replacementStateEventInfo);
    EXPECT_EQ(stateSensor->getSensorEventInfo(), replacementStateEventInfo);
    stateSensor->setRefreshed(false);
    EXPECT_FALSE(stateSensor->isRefreshed());
    stateSensor->setRefreshed(true);
    EXPECT_TRUE(stateSensor->isRefreshed());
    stateSensor->setLastUpdatedTimeStamp(25);
    EXPECT_FALSE(stateSensor->needsUpdate(25));
    EXPECT_TRUE(
        stateSensor->needsUpdate(25 + stateSensor->refreshLimitInUsec + 1));
}
#endif

TEST_F(TerminusTest, addNewPdrsAddsOnlyNewObjects)
{
    // A terminus that already has one state sensor parsed from its initial PDR
    // repository, modelling discovery completed at host power-on.
    std::string uuid("00000000-0000-0000-0000-000000000401");
    Terminus terminus(0x41, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("AddNewPdrsTerminus");

    terminus.pdrs.emplace_back(makeSensorAuxNamePdr(0x401));
    terminus.pdrs.emplace_back(makeStateSensorPdr(
        0x401, PLDM_ENTITY_SYS_BOARD, PLDM_STATESET_ID_HEALTHSTATE, true));
    ASSERT_TRUE(terminus.parsePDRs());
    ASSERT_EQ(1u, terminus.stateSensors.size());
    size_t pdrsBefore = terminus.pdrs.size();
    size_t stateSensorPdrsBefore = terminus.stateSensorPdrs.size();

    // A pldmPDRRepositoryChgEvent reports a late-appearing sensor (e.g. a DRAM
    // temp sensor after MB2). addNewPdrs must create only the new object and
    // leave the pre-existing one untouched.
    std::vector<std::vector<uint8_t>> newPdrs{
        makeSensorAuxNamePdr(0x402),
        makeStateSensorPdr(0x402, PLDM_ENTITY_SYS_BOARD,
                           PLDM_STATESET_ID_HEALTHSTATE, true)};
    terminus.addNewPdrs(newPdrs);

    EXPECT_EQ(2u, terminus.stateSensors.size());
    EXPECT_EQ(stateSensorPdrsBefore + 1u, terminus.stateSensorPdrs.size());
    EXPECT_EQ(pdrsBefore + newPdrs.size(), terminus.pdrs.size());
}

TEST_F(TerminusTest, addNewPdrsRetainsUnrecognizedRawPdr)
{
    std::string uuid("00000000-0000-0000-0000-000000000403");
    Terminus terminus(0x43, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("AddNewPdrsUnknownTerminus");

    // A PDR whose type is not one platform-mc creates objects for. The raw PDR
    // must still be retained in the repository, but no sensor/effecter object
    // is created and parseOnePdrIntoCache reports it as unrecognized.
    std::vector<uint8_t> unknownPdr{
        0x0,  0x0, 0x0, 0x5, // record handle = 5
        0x1,                 // PDRHeaderVersion
        0xFE,                // PDRType (not handled)
        0x0,  0x0,           // recordChangeNumber
        0x2,  0x0,           // dataLength
        0xAA, 0xBB};         // opaque body
    EXPECT_FALSE(terminus.parseOnePdrIntoCache(unknownPdr));

    std::vector<std::vector<uint8_t>> newPdrs{unknownPdr};
    terminus.addNewPdrs(newPdrs);

    EXPECT_EQ(1u, terminus.pdrs.size());
    EXPECT_TRUE(terminus.stateSensors.empty());
    EXPECT_TRUE(terminus.numericSensors.empty());
    EXPECT_TRUE(terminus.numericEffecters.empty());
    EXPECT_TRUE(terminus.stateEffecters.empty());
}

static std::vector<uint8_t> makeNumericSensorPdrBytes(uint16_t sensorId)
{
    return {
        0x1,
        0x0,
        0x0,
        0x0, // record handle
        0x1, // PDRHeaderVersion
        PLDM_NUMERIC_SENSOR_PDR,
        0x0,
        0x0, // recordChangeNumber
        PLDM_PDR_NUMERIC_SENSOR_PDR_FIXED_LENGTH +
            PLDM_PDR_NUMERIC_SENSOR_PDR_VARIED_SENSOR_DATA_SIZE_MIN_LENGTH +
            PLDM_PDR_NUMERIC_SENSOR_PDR_VARIED_RANGE_FIELD_MIN_LENGTH,
        0, // dataLength
        0,
        0, // PLDMTerminusHandle
        static_cast<uint8_t>(sensorId & 0xFF),
        static_cast<uint8_t>((sensorId >> 8) & 0xFF),
        PLDM_ENTITY_POWER_SUPPLY,
        0,   // entityType
        1,
        0,   // entityInstanceNumber
        0x1,
        0x0, // containerID
        PLDM_NO_INIT,
        false,
        PLDM_SENSOR_UNIT_DEGRESS_C, // baseUnit
        1,                          // unitModifier
        0,
        0,
        0,
        0,
        0,
        0,
        0,
        true,
        PLDM_RANGE_FIELD_FORMAT_SINT8,
        0,
        0,
        0xc0,
        0x3f, // resolution=1.5
        0,
        0,
        0x80,
        0x3f, // offset=1.0
        0,
        0,
        0,
        0,
        2,
        0,
        0,
        0,
        0,
        0x80,
        0x3f,
        0,
        0,
        0x80,
        0x3f,
        255,
        0,
        PLDM_RANGE_FIELD_FORMAT_UINT8,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
    };
}

TEST_F(TerminusTest, hasEntitiesTest)
{
    std::string uuid("00000000-0000-0000-0000-000000000530");
    Terminus terminus(0x53, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("HasEntitiesTerminus");

    EXPECT_FALSE(terminus.hasEntities());
    terminus.pdrs.emplace_back(makeNumericSensorPdrBytes(0x601));
    EXPECT_FALSE(terminus.hasEntities());
    ASSERT_TRUE(terminus.parsePDRs());
    ASSERT_EQ(1u, terminus.numericSensors.size());
    ASSERT_NE(nullptr, terminus.numericSensors.front());
    EXPECT_TRUE(terminus.hasEntities());
}

TEST_F(TerminusTest, pdrTypeConsumedClassifiesTypes)
{
    // Types parseOnePdrIntoCache() turns into a cache entry / D-Bus object.
    EXPECT_TRUE(Terminus::pdrTypeConsumed(PLDM_SENSOR_AUXILIARY_NAMES_PDR));
    EXPECT_TRUE(Terminus::pdrTypeConsumed(PLDM_EFFECTER_AUXILIARY_NAMES_PDR));
    EXPECT_TRUE(Terminus::pdrTypeConsumed(PLDM_NUMERIC_SENSOR_PDR));
    EXPECT_TRUE(Terminus::pdrTypeConsumed(PLDM_NUMERIC_EFFECTER_PDR));
    EXPECT_TRUE(Terminus::pdrTypeConsumed(PLDM_STATE_SENSOR_PDR));
    EXPECT_TRUE(Terminus::pdrTypeConsumed(PLDM_PDR_ENTITY_ASSOCIATION));
    EXPECT_TRUE(Terminus::pdrTypeConsumed(PLDM_STATE_EFFECTER_PDR));
    EXPECT_TRUE(Terminus::pdrTypeConsumed(PLDM_OEM_PDR));
    // Types platform-mc does not consume: no derived object.
    EXPECT_FALSE(Terminus::pdrTypeConsumed(PLDM_OEM_DEVICE_PDR));
    EXPECT_FALSE(Terminus::pdrTypeConsumed(0xFE));
}

TEST_F(TerminusTest, oemPdrSubTypeReportsSubType)
{
    std::string uuid("00000000-0000-0000-0000-000000000510");
    Terminus terminus(0x50, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    // OEM energy-count PDR: sub-type byte == 3.
    EXPECT_EQ(3, terminus.oemPdrSubType(makeNvidiaEnergyCountOemPdr(0x500)));
    // Generic OEM PDR: returns its raw sub-type byte (0xCC from makeOemPdr).
    EXPECT_EQ(0xCC, terminus.oemPdrSubType(makeOemPdr()));
    // OEM PDR with no vendor data -> cannot classify.
    EXPECT_EQ(-1, terminus.oemPdrSubType(makeZeroLengthOemPdr()));
    // Non-OEM PDR -> -1.
    EXPECT_EQ(-1, terminus.oemPdrSubType(
                      makeStateSensorPdr(0x501, PLDM_ENTITY_SYS_BOARD,
                                         PLDM_STATESET_ID_HEALTHSTATE, true)));
    // Too short to hold a PDR header -> -1.
    std::vector<uint8_t> tiny{0x1, 0x2};
    EXPECT_EQ(-1, terminus.oemPdrSubType(tiny));
}

TEST_F(TerminusTest, isPdrAlreadyAppliedDetectsExistingObjects)
{
    std::string uuid("00000000-0000-0000-0000-000000000520");
    Terminus terminus(0x52, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("IsPdrAppliedTerminus");

    // Seed the terminus with one of each object-owning kind.
    terminus.pdrs.emplace_back(makeSensorAuxNamePdr(0x600));
    terminus.pdrs.emplace_back(makeStateSensorPdr(
        0x600, PLDM_ENTITY_SYS_BOARD, PLDM_STATESET_ID_HEALTHSTATE, true));
    terminus.pdrs.emplace_back(makeNumericSensorPdrBytes(0x601));
    terminus.pdrs.emplace_back(makeNvidiaEnergyCountOemPdr(0x602));
    terminus.pdrs.emplace_back(
        makeAuxNamePdr(0x603, PLDM_EFFECTER_AUXILIARY_NAMES_PDR));
    terminus.pdrs.emplace_back(makeNumericEffecterPdr(0x603, true));
    terminus.pdrs.emplace_back(
        makeAuxNamePdr(0x604, PLDM_EFFECTER_AUXILIARY_NAMES_PDR));
    terminus.pdrs.emplace_back(makeStateEffecterPdr(
        0x604, PLDM_ENTITY_SYS_BOARD, PLDM_STATESET_ID_HEALTHSTATE));
    ASSERT_TRUE(terminus.parsePDRs());
    ASSERT_EQ(1u, terminus.numericEffecters.size());
    ASSERT_EQ(1u, terminus.stateEffecters.size());

    // Present objects are detected, keyed by id (found path of each case).
    EXPECT_TRUE(terminus.isPdrAlreadyApplied(makeStateSensorPdr(
        0x600, PLDM_ENTITY_SYS_BOARD, PLDM_STATESET_ID_HEALTHSTATE, true)));
    EXPECT_TRUE(terminus.isPdrAlreadyApplied(makeSensorAuxNamePdr(0x600)));
    EXPECT_TRUE(terminus.isPdrAlreadyApplied(makeNumericSensorPdrBytes(0x601)));
    EXPECT_TRUE(
        terminus.isPdrAlreadyApplied(makeNvidiaEnergyCountOemPdr(0x602)));
    EXPECT_TRUE(
        terminus.isPdrAlreadyApplied(makeNumericEffecterPdr(0x603, true)));
    EXPECT_TRUE(terminus.isPdrAlreadyApplied(
        makeAuxNamePdr(0x603, PLDM_EFFECTER_AUXILIARY_NAMES_PDR)));
    EXPECT_TRUE(terminus.isPdrAlreadyApplied(makeStateEffecterPdr(
        0x604, PLDM_ENTITY_SYS_BOARD, PLDM_STATESET_ID_HEALTHSTATE)));

    // Absent ids / every consumed type's not-found path.
    EXPECT_FALSE(terminus.isPdrAlreadyApplied(makeStateSensorPdr(
        0x6FF, PLDM_ENTITY_SYS_BOARD, PLDM_STATESET_ID_HEALTHSTATE, true)));
    EXPECT_FALSE(
        terminus.isPdrAlreadyApplied(makeNumericSensorPdrBytes(0x6FE)));
    EXPECT_FALSE(
        terminus.isPdrAlreadyApplied(makeNumericEffecterPdr(0x6FD, true)));
    EXPECT_FALSE(terminus.isPdrAlreadyApplied(makeStateEffecterPdr(
        0x6FC, PLDM_ENTITY_SYS_BOARD, PLDM_STATESET_ID_HEALTHSTATE)));
    EXPECT_FALSE(terminus.isPdrAlreadyApplied(makeSensorAuxNamePdr(0x6FA)));
    EXPECT_FALSE(terminus.isPdrAlreadyApplied(
        makeAuxNamePdr(0x6FB, PLDM_EFFECTER_AUXILIARY_NAMES_PDR)));

    // Non-energy OEM PDR and a zero-length OEM PDR are not 1:1 objects.
    EXPECT_FALSE(terminus.isPdrAlreadyApplied(makeOemPdr()));
    EXPECT_FALSE(terminus.isPdrAlreadyApplied(makeZeroLengthOemPdr()));

    // A type platform-mc does not consume, and a too-short buffer.
    std::vector<uint8_t> devicePdr{0x0, 0x0, 0x0, 0x1, 0x1, PLDM_OEM_DEVICE_PDR,
                                   0x0, 0x0, 0x0, 0x0};
    EXPECT_FALSE(terminus.isPdrAlreadyApplied(devicePdr));
    std::vector<uint8_t> tiny{0x1, 0x2};
    EXPECT_FALSE(terminus.isPdrAlreadyApplied(tiny));
}

TEST_F(TerminusTest, addNewPdrsSkipsAlreadyPresent)
{
    std::string uuid("00000000-0000-0000-0000-000000000530");
    Terminus terminus(0x53, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("AddNewPdrsSkipTerminus");

    terminus.pdrs.emplace_back(makeSensorAuxNamePdr(0x701));
    terminus.pdrs.emplace_back(makeStateSensorPdr(
        0x701, PLDM_ENTITY_SYS_BOARD, PLDM_STATESET_ID_HEALTHSTATE, true));
    ASSERT_TRUE(terminus.parsePDRs());
    ASSERT_EQ(1u, terminus.stateSensors.size());
    size_t pdrsBefore = terminus.pdrs.size();

    // A terminus re-reports its existing sensor as ADDED across a power-cycle.
    // Every PDR is already present, so nothing is applied and no duplicate
    // object/raw PDR is created.
    std::vector<std::vector<uint8_t>> reAdded{
        makeSensorAuxNamePdr(0x701),
        makeStateSensorPdr(0x701, PLDM_ENTITY_SYS_BOARD,
                           PLDM_STATESET_ID_HEALTHSTATE, true)};
    EXPECT_EQ(0u, terminus.addNewPdrs(reAdded));
    EXPECT_EQ(1u, terminus.stateSensors.size());
    EXPECT_EQ(pdrsBefore, terminus.pdrs.size());

    // A genuinely new sensor in the same batch is still applied.
    std::vector<std::vector<uint8_t>> mixed{
        makeSensorAuxNamePdr(0x701), // already present -> skipped
        makeSensorAuxNamePdr(0x702),
        makeStateSensorPdr(0x702, PLDM_ENTITY_SYS_BOARD,
                           PLDM_STATESET_ID_HEALTHSTATE, true)};
    EXPECT_EQ(2u, terminus.addNewPdrs(mixed));
    EXPECT_EQ(2u, terminus.stateSensors.size());
}

TEST_F(TerminusTest, rearmPolledEffecterOnPdrReapply)
{
    std::string uuid("00000000-0000-0000-0000-000000000531");
    Terminus terminus(0x55, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("RearmReapplyTerminus");

    terminus.pdrs.emplace_back(makeNamedAuxNamePdr(
        0x0845, PLDM_EFFECTER_AUXILIARY_NAMES_PDR, "PCIeRPLinkCtrl_0"));
    terminus.pdrs.emplace_back(makePcieLinkMaskEffecterPdr(0x0845));
    ASSERT_TRUE(terminus.parsePDRs());
    ASSERT_EQ(1u, terminus.numericEffecters.size());
    auto tracked = terminus.numericEffecters[0];
    ASSERT_TRUE(tracked->trackOperationalState);

    // The device closed its write window: updateValue() observed a terminal
    // operational state and disarmed tracking.
    tracked->needsUpdate = false;

    // SatMC re-reports the same PDRs as ADDED on the next power cycle. Nothing
    // is applied, but the effecter must be re-armed so the new window is seen.
    std::vector<std::vector<uint8_t>> reAdded{
        makeNamedAuxNamePdr(0x0845, PLDM_EFFECTER_AUXILIARY_NAMES_PDR,
                            "PCIeRPLinkCtrl_0"),
        makePcieLinkMaskEffecterPdr(0x0845)};
    EXPECT_EQ(0u, terminus.addNewPdrs(reAdded));
    EXPECT_EQ(1u, terminus.numericEffecters.size());
    EXPECT_TRUE(tracked->needsUpdate);
}

TEST_F(TerminusTest, rearmPolledEffecterOnPdrApplyNewRecord)
{
    std::string uuid("00000000-0000-0000-0000-000000000532");
    Terminus terminus(0x56, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("RearmNewRecordTerminus");

    terminus.pdrs.emplace_back(makeNamedAuxNamePdr(
        0x0845, PLDM_EFFECTER_AUXILIARY_NAMES_PDR, "PCIeRPLinkCtrl_0"));
    terminus.pdrs.emplace_back(makePcieLinkMaskEffecterPdr(0x0845));
    ASSERT_TRUE(terminus.parsePDRs());
    ASSERT_EQ(1u, terminus.numericEffecters.size());
    auto tracked = terminus.numericEffecters[0];
    ASSERT_TRUE(tracked->trackOperationalState);
    tracked->needsUpdate = false;

    // A batch carrying a genuinely new, unrelated PDR still re-arms the tracked
    // effecter: the sweep is driven by "this terminus refreshed its
    // repository", not by whether the effecter's own record handle was listed.
    std::vector<std::vector<uint8_t>> mixed{
        makeSensorAuxNamePdr(0x701),
        makeStateSensorPdr(0x701, PLDM_ENTITY_SYS_BOARD,
                           PLDM_STATESET_ID_HEALTHSTATE, true)};
    EXPECT_EQ(2u, terminus.addNewPdrs(mixed));
    EXPECT_TRUE(tracked->needsUpdate);
}

TEST_F(TerminusTest, rearmPolledEffecterLeavesOrdinaryEffectersAlone)
{
    std::string uuid("00000000-0000-0000-0000-000000000533");
    Terminus terminus(0x57, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("RearmScopeTerminus");

    terminus.pdrs.emplace_back(makeNamedAuxNamePdr(
        0x0845, PLDM_EFFECTER_AUXILIARY_NAMES_PDR, "PCIeRPLinkCtrl_0"));
    terminus.pdrs.emplace_back(makePcieLinkMaskEffecterPdr(0x0845));
    terminus.pdrs.emplace_back(makeNumericEffecterPdr(0x0846, false));
    terminus.pdrs.emplace_back(makeStateEffecterPdr(
        0x0847, PLDM_ENTITY_SYS_BOARD, PLDM_STATESET_ID_HEALTHSTATE));
    ASSERT_TRUE(terminus.parsePDRs());
    ASSERT_EQ(2u, terminus.numericEffecters.size());
    ASSERT_EQ(1u, terminus.stateEffecters.size());

    for (auto& effecter : terminus.numericEffecters)
    {
        effecter->needsUpdate = false;
    }
    terminus.stateEffecters[0]->needsUpdate = false;

    // Only the tracked effecter is re-armed. Ordinary numeric effecters keep
    // their one-shot read semantics, and state effecters are out of scope.
    EXPECT_EQ(1u, terminus.rearmTrackedEffecters());
    for (auto& effecter : terminus.numericEffecters)
    {
        EXPECT_EQ(effecter->trackOperationalState, effecter->needsUpdate);
    }
    EXPECT_FALSE(terminus.stateEffecters[0]->needsUpdate);

    // Idempotent: an already-armed effecter is not counted twice.
    EXPECT_EQ(0u, terminus.rearmTrackedEffecters());
}

TEST_F(TerminusTest, canReplacePdrIncrementallyClassifiesTypes)
{
    std::string uuid("00000000-0000-0000-0000-000000000540");
    Terminus terminus(0x54, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    // PDR types that own exactly one derived object can be replaced in place.
    EXPECT_TRUE(
        terminus.canReplacePdrIncrementally(makeNumericSensorPdrBytes(0x800)));
    EXPECT_TRUE(terminus.canReplacePdrIncrementally(makeStateSensorPdr(
        0x800, PLDM_ENTITY_SYS_BOARD, PLDM_STATESET_ID_HEALTHSTATE, true)));
    EXPECT_TRUE(terminus.canReplacePdrIncrementally(
        makeNumericEffecterPdr(0x800, true)));
    EXPECT_TRUE(terminus.canReplacePdrIncrementally(makeStateEffecterPdr(
        0x800, PLDM_ENTITY_SYS_BOARD, PLDM_STATESET_ID_HEALTHSTATE)));
    // Only the OEM energy-count sub-type maps 1:1 to a sensor object.
    EXPECT_TRUE(terminus.canReplacePdrIncrementally(
        makeNvidiaEnergyCountOemPdr(0x800)));

    // A generic OEM PDR (non energy-count sub-type) does not map 1:1.
    EXPECT_FALSE(terminus.canReplacePdrIncrementally(makeOemPdr()));
    // An OEM PDR too short to hold the sub-type byte.
    EXPECT_FALSE(terminus.canReplacePdrIncrementally(makeZeroLengthOemPdr()));
    // A type with no 1:1 object mapping (aux names) falls through to default.
    EXPECT_FALSE(
        terminus.canReplacePdrIncrementally(makeSensorAuxNamePdr(0x800)));
    // Too short to hold a PDR header.
    std::vector<uint8_t> tiny{0x1, 0x2};
    EXPECT_FALSE(terminus.canReplacePdrIncrementally(tiny));
}

TEST_F(TerminusTest, removeModifiedPdrObjectsRemovesEachObjectKind)
{
    std::string uuid("00000000-0000-0000-0000-000000000550");
    Terminus terminus(0x55, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("RemoveModifiedTerminus");

    // Seed one of each object-owning kind, mirroring a discovered repository.
    terminus.pdrs.emplace_back(makeSensorAuxNamePdr(0x600));
    terminus.pdrs.emplace_back(makeStateSensorPdr(
        0x600, PLDM_ENTITY_SYS_BOARD, PLDM_STATESET_ID_HEALTHSTATE, true));
    terminus.pdrs.emplace_back(makeNumericSensorPdrBytes(0x601));
    terminus.pdrs.emplace_back(makeNvidiaEnergyCountOemPdr(0x602));
    terminus.pdrs.emplace_back(
        makeAuxNamePdr(0x603, PLDM_EFFECTER_AUXILIARY_NAMES_PDR));
    terminus.pdrs.emplace_back(makeNumericEffecterPdr(0x603, true));
    terminus.pdrs.emplace_back(
        makeAuxNamePdr(0x604, PLDM_EFFECTER_AUXILIARY_NAMES_PDR));
    terminus.pdrs.emplace_back(makeStateEffecterPdr(
        0x604, PLDM_ENTITY_SYS_BOARD, PLDM_STATESET_ID_HEALTHSTATE));
    ASSERT_TRUE(terminus.parsePDRs());
    // numericSensors holds both the numeric sensor and the OEM energy sensor.
    ASSERT_EQ(2u, terminus.numericSensors.size());
    ASSERT_EQ(1u, terminus.stateSensors.size());
    ASSERT_EQ(1u, terminus.numericEffecters.size());
    ASSERT_EQ(1u, terminus.stateEffecters.size());

    // A short raw PDR already in the repository exercises the header-size guard
    // in the record-handle erase pass without being parsed.
    terminus.pdrs.emplace_back(std::vector<uint8_t>{0x1, 0x2});

    std::vector<std::vector<uint8_t>> modified{
        // Too short to hold a PDR header -> skipped.
        std::vector<uint8_t>{0x1, 0x2},
        // Each 1:1 object-owning kind -> object and cache entry removed.
        makeStateSensorPdr(0x600, PLDM_ENTITY_SYS_BOARD,
                           PLDM_STATESET_ID_HEALTHSTATE, true),
        makeNumericSensorPdrBytes(0x601), makeNvidiaEnergyCountOemPdr(0x602),
        makeNumericEffecterPdr(0x603, true),
        makeStateEffecterPdr(0x604, PLDM_ENTITY_SYS_BOARD,
                             PLDM_STATESET_ID_HEALTHSTATE),
        // Non energy-count OEM PDR and a zero-length OEM PDR: no 1:1 object.
        makeOemPdr(), makeZeroLengthOemPdr(),
        // A type with no 1:1 object mapping routes to full rebuild elsewhere.
        makeSensorAuxNamePdr(0x600)};
    terminus.removeModifiedPdrObjects(modified);

    EXPECT_TRUE(terminus.numericSensors.empty());
    EXPECT_TRUE(terminus.stateSensors.empty());
    EXPECT_TRUE(terminus.numericEffecters.empty());
    EXPECT_TRUE(terminus.stateEffecters.empty());
    EXPECT_TRUE(terminus.numericSensorPdrs.empty());
    EXPECT_TRUE(terminus.stateSensorPdrs.empty());
    EXPECT_TRUE(terminus.numericEffecterPdrs.empty());
    EXPECT_TRUE(terminus.stateEffecterPdrs.empty());
    EXPECT_TRUE(terminus.oemEnergyCountNumericSensorPdrs.empty());
}

TEST_F(TerminusTest, removeModifiedPdrObjectsKeepsOtherObjectsAndEmptySlots)
{
    std::string uuid("00000000-0000-0000-0000-000000000551");
    Terminus terminus(0x58, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("RemoveSelectiveTerminus");

    // Two sets of objects: ids 0x610..0x614 are modified, ids 0x620..0x624
    // stay.
    for (const uint16_t base : {0x610, 0x620})
    {
        terminus.pdrs.emplace_back(makeSensorAuxNamePdr(base));
        terminus.pdrs.emplace_back(makeStateSensorPdr(
            base, PLDM_ENTITY_SYS_BOARD, PLDM_STATESET_ID_HEALTHSTATE, true));
        terminus.pdrs.emplace_back(makeNumericSensorPdrBytes(base + 1));
        terminus.pdrs.emplace_back(makeNvidiaEnergyCountOemPdr(base + 2));
        const std::string suffix = std::to_string(base);
        terminus.pdrs.emplace_back(makeNamedAuxNamePdr(
            base + 3, PLDM_EFFECTER_AUXILIARY_NAMES_PDR, "NumEff" + suffix));
        terminus.pdrs.emplace_back(makeNumericEffecterPdr(base + 3, true));
        terminus.pdrs.emplace_back(makeNamedAuxNamePdr(
            base + 4, PLDM_EFFECTER_AUXILIARY_NAMES_PDR, "StateEff" + suffix));
        terminus.pdrs.emplace_back(makeStateEffecterPdr(
            base + 4, PLDM_ENTITY_SYS_BOARD, PLDM_STATESET_ID_HEALTHSTATE));
    }
    ASSERT_TRUE(terminus.parsePDRs());
    ASSERT_EQ(4u, terminus.numericSensors.size());
    ASSERT_EQ(2u, terminus.stateSensors.size());
    ASSERT_EQ(2u, terminus.numericEffecters.size());
    ASSERT_EQ(2u, terminus.stateEffecters.size());

    // Empty slots in every cache: skipped, never dereferenced.
    terminus.numericSensors.push_back(nullptr);
    terminus.stateSensors.push_back(nullptr);
    terminus.numericEffecters.push_back(nullptr);
    terminus.stateEffecters.push_back(nullptr);
    terminus.numericSensorPdrs.push_back(nullptr);
    terminus.numericEffecterPdrs.push_back(nullptr);
    terminus.oemEnergyCountNumericSensorPdrs.push_back(nullptr);
    const auto numericSensorPdrCount = terminus.numericSensorPdrs.size();
    const auto numericEffecterPdrCount = terminus.numericEffecterPdrs.size();
    const auto energyPdrCount = terminus.oemEnergyCountNumericSensorPdrs.size();

    terminus.removeModifiedPdrObjects(
        {makeStateSensorPdr(0x610, PLDM_ENTITY_SYS_BOARD,
                            PLDM_STATESET_ID_HEALTHSTATE, true),
         makeNumericSensorPdrBytes(0x611), makeNvidiaEnergyCountOemPdr(0x612),
         makeNumericEffecterPdr(0x613, true),
         makeStateEffecterPdr(0x614, PLDM_ENTITY_SYS_BOARD,
                              PLDM_STATESET_ID_HEALTHSTATE)});

    // The modified ones are gone, the others and the empty slots are kept.
    EXPECT_EQ(2u + 1u, terminus.numericSensors.size());
    EXPECT_EQ(1u + 1u, terminus.stateSensors.size());
    EXPECT_EQ(1u + 1u, terminus.numericEffecters.size());
    EXPECT_EQ(1u + 1u, terminus.stateEffecters.size());
    EXPECT_EQ(numericSensorPdrCount - 1, terminus.numericSensorPdrs.size());
    EXPECT_EQ(numericEffecterPdrCount - 1, terminus.numericEffecterPdrs.size());
    EXPECT_EQ(energyPdrCount - 1,
              terminus.oemEnergyCountNumericSensorPdrs.size());

    // Records that fail to parse leave every object alone.
    auto truncated = [](uint8_t type) {
        std::vector<uint8_t> pdr(sizeof(pldm_pdr_hdr) + 2, 0);
        auto* hdr = reinterpret_cast<pldm_pdr_hdr*>(pdr.data());
        hdr->version = 1;
        hdr->type = type;
        hdr->length = htole16(2);
        return pdr;
    };
    std::vector<std::vector<uint8_t>> malformed{
        truncated(PLDM_NUMERIC_SENSOR_PDR), truncated(PLDM_STATE_SENSOR_PDR),
        truncated(PLDM_NUMERIC_EFFECTER_PDR),
        truncated(PLDM_STATE_EFFECTER_PDR)};
    for (auto& pdr : makeMalformedEnergyCountOemPdrs())
    {
        malformed.push_back(std::move(pdr));
    }
    terminus.removeModifiedPdrObjects(malformed);
    EXPECT_EQ(2u + 1u, terminus.numericSensors.size());
    EXPECT_EQ(1u + 1u, terminus.stateSensors.size());
    EXPECT_EQ(1u + 1u, terminus.numericEffecters.size());
    EXPECT_EQ(1u + 1u, terminus.stateEffecters.size());
}

TEST_F(TerminusTest, addNewPdrsCreatesObjectsForEachNewObjectKind)
{
    std::string uuid("00000000-0000-0000-0000-000000000552");
    Terminus terminus(0x59, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("AddNewKindsTerminus");

    EXPECT_EQ(6u,
              terminus.addNewPdrs(
                  {makeNumericSensorPdrBytes(0x640),
                   makeNamedAuxNamePdr(0x641, PLDM_EFFECTER_AUXILIARY_NAMES_PDR,
                                       "NewNumEffecter"),
                   makeNumericEffecterPdr(0x641, true),
                   makeNamedAuxNamePdr(0x642, PLDM_EFFECTER_AUXILIARY_NAMES_PDR,
                                       "NewStateEffecter"),
                   makeStateEffecterPdr(0x642, PLDM_ENTITY_SYS_BOARD,
                                        PLDM_STATESET_ID_HEALTHSTATE),
                   makeNvidiaEnergyCountOemPdr(0x643)}));
    EXPECT_EQ(2u, terminus.numericSensors.size());
    EXPECT_EQ(1u, terminus.numericEffecters.size());
    EXPECT_EQ(1u, terminus.stateEffecters.size());
}

TEST_F(TerminusTest, clearParsedPdrCachesEmptiesTypedCaches)
{
    std::string uuid("00000000-0000-0000-0000-000000000560");
    Terminus terminus(0x56, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("ClearCachesTerminus");
    terminus.setInstance(3);

    terminus.pdrs.emplace_back(makeSensorAuxNamePdr(0x900));
    terminus.pdrs.emplace_back(makeStateSensorPdr(
        0x900, PLDM_ENTITY_SYS_BOARD, PLDM_STATESET_ID_HEALTHSTATE, true));
    terminus.pdrs.emplace_back(makeNumericSensorPdrBytes(0x901));
    terminus.pdrs.emplace_back(makeNvidiaEnergyCountOemPdr(0x902));
    terminus.pdrs.emplace_back(makeOemPdr());
    terminus.pdrs.emplace_back(makeEntityAssociationPdr());
    terminus.pdrs.emplace_back(
        makeAuxNamePdr(0x903, PLDM_EFFECTER_AUXILIARY_NAMES_PDR));
    terminus.pdrs.emplace_back(makeStateEffecterPdr(
        0x903, PLDM_ENTITY_SYS_BOARD, PLDM_STATESET_ID_HEALTHSTATE));
    ASSERT_TRUE(terminus.parsePDRs());
    ASSERT_FALSE(terminus.numericSensorPdrs.empty());
    ASSERT_FALSE(terminus.stateSensorPdrs.empty());
    ASSERT_FALSE(terminus.sensorAuxiliaryNamesTbl.empty());
    ASSERT_FALSE(terminus.effecterAuxiliaryNamesTbl.empty());
    ASSERT_FALSE(terminus.stateEffecterPdrs.empty());
    ASSERT_FALSE(terminus.oemPdrs.empty());
    ASSERT_FALSE(terminus.oemEnergyCountNumericSensorPdrs.empty());
    const EntityInfo chassis{0, PLDM_ENTITY_SYSTEM_CHASSIS, 1};
    findInventory(terminus, chassis);
    auto& entityTree = InventoryManager::get().entityTree(terminus.getTid());
    ASSERT_TRUE(entityTree.find(EntityId{chassis})->isBound());

    terminus.clearParsedPdrCaches();

    EXPECT_TRUE(terminus.numericSensorPdrs.empty());
    EXPECT_TRUE(terminus.stateSensorPdrs.empty());
    EXPECT_TRUE(terminus.numericEffecterPdrs.empty());
    EXPECT_TRUE(terminus.stateEffecterPdrs.empty());
    EXPECT_TRUE(terminus.sensorAuxiliaryNamesTbl.empty());
    EXPECT_TRUE(terminus.effecterAuxiliaryNamesTbl.empty());
    EXPECT_TRUE(terminus.oemPdrs.empty());
    // The rebuilt repository brings its own topology; the registration with
    // InventoryManager stays.
    EXPECT_TRUE(entityTree.empty());
    EXPECT_EQ(3, terminus.getInstance());
    EXPECT_TRUE(terminus.oemEnergyCountNumericSensorPdrs.empty());
}

TEST_F(TerminusTest, fullPdrRebuildRedefinesAContainer)
{
    std::string uuid("00000000-0000-0000-0000-000000000561");
    Terminus terminus(0x57, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    const EntityId chassis{EntityInfo{0, PLDM_ENTITY_SYSTEM_CHASSIS, 1}};
    const EntityId powerSupply{EntityInfo{1, PLDM_ENTITY_POWER_SUPPLY, 1}};
    terminus.pdrs.emplace_back(makeEntityAssociationPdr());
    ASSERT_TRUE(terminus.parsePDRs());
    auto& entityTree = InventoryManager::get().entityTree(terminus.getTid());
    ASSERT_NE(nullptr, entityTree.container(1));
    ASSERT_EQ(chassis, entityTree.container(1)->id);

    // The rebuilt repository has a board, with a CPU, as container 1.
    auto boardPdr = makeEntityAssociationPdr();
    auto* assoc = reinterpret_cast<pldm_pdr_entity_association*>(
        boardPdr.data() + sizeof(pldm_pdr_hdr));
    assoc->container.entity_type = PLDM_ENTITY_SYS_BOARD;
    assoc->children[0].entity_type = PLDM_ENTITY_PROC;
    const EntityId board{EntityInfo{0, PLDM_ENTITY_SYS_BOARD, 1}};
    const EntityId cpu{EntityInfo{1, PLDM_ENTITY_PROC, 1}};

    terminus.clearParsedPdrCaches();
    terminus.pdrs = {boardPdr};
    ASSERT_TRUE(terminus.parsePDRs());

    ASSERT_NE(nullptr, entityTree.container(1));
    EXPECT_EQ(board, entityTree.container(1)->id);
    ASSERT_NE(nullptr, entityTree.children(1));
    EXPECT_EQ(std::set<EntityId>{cpu}, *entityTree.children(1));
    EXPECT_EQ(nullptr, entityTree.find(chassis));
    EXPECT_EQ(nullptr, entityTree.find(powerSupply));
}

// Currently due to async nature of polling this can't be tested.
// TODO: Test this in a different way.

// TEST_F(TerminusTest, TerminusOnOffLineTest)
// {
//     pldm::UUID uuidBad{"f72d6f90-5675-11ed-9b6a-0242ac120003"};
//     pldm::UUID uuid{"f72d6f90-5675-11ed-9b6a-0242ac120002"};
//     pldm::MctpInfos mctpInfos{pldm::MctpInfo(
//         12, uuid, "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe", 1,
//         std::nullopt,
//         "xyz.openbmc_project.MCTP.Endpoint.BindingTypes.PCIe")};

//     /* 1. test discoverMctpTerminus(): check if terminus is discovered
//      * successfully by mock responses */
//     setupResponsesForDiscoverTerminus();
//     terminusManager.discoverMctpTerminus(mctpInfos);
//     EXPECT_EQ(1, termini.size());

//     /* 2. test getTerminus(): check if terminus can be found by uuid */
//     auto terminus = terminusManager.getTerminus(uuidBad);
//     EXPECT_EQ(nullptr, terminus);

//     terminus = terminusManager.getTerminus(uuid);
//     EXPECT_NE(nullptr, terminus);
//     EXPECT_EQ(uuid, terminus->getUuid());

//     /* 3. test initTerminus(): check if sensor is created successfully by
//     mock
//      * response */
//     setupResponsesForInitTerminus();
//     stdexec::sync_wait(platformManager.initTerminus());
//     EXPECT_EQ(1, terminus->numericSensorPdrs.size());

//     /* 4. test updateReading(): check if sensor PDIs are good */
//     auto numericSensor = terminus->numericSensors[0];
//     numericSensor->updateReading(true, true, 10);
//     EXPECT_EQ(true, numericSensor->availabilityIntf->available());
//     EXPECT_EQ(true, numericSensor->operationalStatusIntf->functional());
//     // raw = 10, converted value= 10*1.5 + 1 = 16
//     EXPECT_EQ(16, numericSensor->valueIntf->value());

//     /* 5. test setOffline(): check if sensor PDIs are in offline state*/
//     sensorManager.setOffline(terminus->getTid());
//     EXPECT_EQ(false, numericSensor->operationalStatusIntf->functional());
//     EXPECT_THAT(numericSensor->valueIntf->value(), testing::IsNan());

//     /* 6. test setOnline(): check if sensor PDIs are in online state */
//     setupResponsesForStartPolling();
//     sensorManager.setOnline(terminus->getTid());
//     runEventLoopForMilliseconds(2000);
//     EXPECT_EQ(true, numericSensor->operationalStatusIntf->functional());
//     // raw = 18, converted value= 18*1.5 + 1 = 28
//     EXPECT_EQ(28, numericSensor->valueIntf->value());
// }

#ifdef ENABLE_NST
namespace
{

std::vector<uint8_t> makeCpuEffecterPdr(uint16_t effecterId, uint8_t baseUnit)
{
    pldm_numeric_effecter_value_pdr pdr{};
    pdr.hdr.record_handle = effecterId;
    pdr.hdr.version = 1;
    pdr.hdr.type = PLDM_NUMERIC_EFFECTER_PDR;
    pdr.terminus_handle = 1;
    pdr.effecter_id = effecterId;
    pdr.entity_type = PLDM_ENTITY_PROC;
    pdr.entity_instance = 1;
    pdr.container_id = 1;
    pdr.effecter_init = PLDM_NO_INIT;
    pdr.effecter_auxiliary_names = true;
    pdr.base_unit = baseUnit;
    pdr.is_linear = true;
    pdr.effecter_data_size = PLDM_EFFECTER_DATA_SIZE_UINT16;
    pdr.resolution = 1.0f;
    pdr.range_field_format = PLDM_RANGE_FIELD_FORMAT_UINT16;
    pdr.range_field_support.byte = 0x1F;
    pdr.max_settable.value_u16 = 600;
    pdr.min_settable.value_u16 = 50;
    pdr.nominal_value.value_u16 = 500;
    pdr.normal_max.value_u16 = 600;
    pdr.normal_min.value_u16 = 50;
    pdr.rated_max.value_u16 = 600;
    pdr.rated_min.value_u16 = 50;
    return serializeNumericEffecterPdr(pdr);
}

std::shared_ptr<pldm_numeric_sensor_value_pdr> makeWattSensorPdr(
    uint16_t sensorId, uint16_t entityType)
{
    auto pdr = std::make_shared<pldm_numeric_sensor_value_pdr>();
    pdr->sensor_id = sensorId;
    pdr->entity_type = entityType;
    pdr->entity_instance_num = 1;
    pdr->container_id = 1;
    pdr->base_unit = PLDM_SENSOR_UNIT_WATTS;
    pdr->sensor_data_size = PLDM_SENSOR_DATA_SIZE_UINT8;
    pdr->resolution = 1.0f;
    pdr->update_interval = 1.0f;
    pdr->max_readable.value_u8 = 200;
    pdr->range_field_format = PLDM_RANGE_FIELD_FORMAT_UINT8;
    return pdr;
}

void setSensorAuxName(Terminus& terminus, uint16_t id, const std::string& name)
{
    using pldm::platform_mc::AuxiliaryNames;
    using pldm::platform_mc::SensorAuxiliaryNames;
    terminus.sensorAuxiliaryNamesTbl.emplace_back(
        std::make_shared<SensorAuxiliaryNames>(id, 1,
                                               AuxiliaryNames{{{"en", name}}}));
}

} // namespace

TEST_F(TerminusTest, NstFactsAreSetOnEverySensorTheTerminusCreates)
{
    std::string uuid("00000000-0000-0000-0000-0000000000C1");
    Terminus terminus(0x61, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("ProcessorModule_0");
    terminus.setCpuIndex(0);
    terminus.setCpuPosition(1);

    // The plain aux name, the old-firmware form that already carries the
    // entity tag, and a sensor without any aux name.
    setSensorAuxName(terminus, 0x411, "Power_0");
    setSensorAuxName(terminus, 0x412, "CPU_0_TempAvg_0");
    terminus.addNumericSensor(makeWattSensorPdr(0x411, PLDM_ENTITY_PROC));
    terminus.addNumericSensor(makeWattSensorPdr(0x412, PLDM_ENTITY_PROC));
    terminus.addNumericSensor(makeWattSensorPdr(0x413, PLDM_ENTITY_PROC));
    ASSERT_EQ(3u, terminus.numericSensors.size());

    const auto& power = terminus.numericSensors[0];
    EXPECT_EQ(power->getSensorName(), "ProcessorModule_0_CPU_0_Power_0");
    EXPECT_EQ(power->nstDefinition, &tal::nst::cpu::power);
    EXPECT_EQ(power->nstIdentity, "CPU_1");

    const auto& temp = terminus.numericSensors[1];
    EXPECT_EQ(temp->getSensorName(), "ProcessorModule_0_CPU_0_TempAvg_0");
    EXPECT_EQ(temp->nstDefinition, &tal::nst::cpu::die_temperature_avg);

    // No aux name: the default name is no catalog row, and no identity is
    // kept for it.
    const auto& unnamed = terminus.numericSensors[2];
    EXPECT_EQ(unnamed->nstDefinition, nullptr);
    EXPECT_TRUE(unnamed->nstIdentity.empty());

    // The vendor energy-count sensor takes the same path.
    setSensorAuxName(terminus, 0x414, "CpuPower_0");
    auto energy =
        std::make_shared<pldm_oem_energycount_numeric_sensor_value_pdr>();
    energy->sensor_id = 0x414;
    energy->entity_type = PLDM_ENTITY_POWER_SUPPLY;
    energy->entity_instance_num = 1;
    energy->container_id = 1;
    energy->base_unit = PLDM_SENSOR_UNIT_WATTS;
    energy->sensor_data_size = PLDM_SENSOR_DATA_SIZE_UINT16;
    energy->max_readable.value_u16 = 1000;
    terminus.addOEMEnergyCountNumericSensor(energy);
    auto plainEnergy =
        std::make_shared<pldm_oem_energycount_numeric_sensor_value_pdr>(
            *energy);
    plainEnergy->sensor_id = 0x415;
    terminus.addOEMEnergyCountNumericSensor(plainEnergy);
    ASSERT_EQ(5u, terminus.numericSensors.size());
    EXPECT_EQ(terminus.numericSensors[3]->nstDefinition,
              &tal::nst::cpu::cpu_rail_power);
    EXPECT_EQ(terminus.numericSensors[3]->nstIdentity, "CPU_1");
    EXPECT_EQ(terminus.numericSensors[4]->nstDefinition, nullptr);
}

TEST_F(TerminusTest, OnlyTheCpuVolatileTdpCapEffecterIsOfferedAsAKnob)
{
    std::string uuid("00000000-0000-0000-0000-0000000000C2");
    Terminus terminus(0x62, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.setTerminusName("ProcessorModule_0");
    terminus.setCpuIndex(0);
    terminus.setCpuPosition(0);

    // The knob; the same with the entity tag in the aux name (old
    // firmware); a watt effecter of another name; a knob name on an
    // effecter that has no watt interface.
    terminus.pdrs.emplace_back(makeNamedAuxNamePdr(
        0x921, PLDM_EFFECTER_AUXILIARY_NAMES_PDR, "TDPPowerVolatile_0"));
    terminus.pdrs.emplace_back(
        makeCpuEffecterPdr(0x921, PLDM_SENSOR_UNIT_WATTS));
    terminus.pdrs.emplace_back(makeNamedAuxNamePdr(
        0x922, PLDM_EFFECTER_AUXILIARY_NAMES_PDR, "CPU_0_TDPPowerVolatile_1"));
    terminus.pdrs.emplace_back(
        makeCpuEffecterPdr(0x922, PLDM_SENSOR_UNIT_WATTS));
    terminus.pdrs.emplace_back(makeNamedAuxNamePdr(
        0x923, PLDM_EFFECTER_AUXILIARY_NAMES_PDR, "TDPPowerNonvolatile_0"));
    terminus.pdrs.emplace_back(
        makeCpuEffecterPdr(0x923, PLDM_SENSOR_UNIT_WATTS));
    terminus.pdrs.emplace_back(makeNamedAuxNamePdr(
        0x924, PLDM_EFFECTER_AUXILIARY_NAMES_PDR, "TDPPowerVolatile_2"));
    terminus.pdrs.emplace_back(
        makeCpuEffecterPdr(0x924, PLDM_SENSOR_UNIT_NONE));
    ASSERT_TRUE(terminus.parsePDRs());
    ASSERT_EQ(4u, terminus.numericEffecters.size());

    EXPECT_NE(terminus.numericEffecters[0]->path.find(
                  "ProcessorModule_0_CPU_0_TDPPowerVolatile_0"),
              std::string::npos);
    EXPECT_NE(terminus.numericEffecters[1]->path.find(
                  "ProcessorModule_0_CPU_0_TDPPowerVolatile_1"),
              std::string::npos);
    for (size_t i = 0; i < 4; ++i)
    {
        const bool watt =
            dynamic_cast<NumericEffecterWattInft*>(
                terminus.numericEffecters[i]->unitIntf.get()) != nullptr;
        EXPECT_EQ(watt, i != 3) << i;
    }
}
#endif
