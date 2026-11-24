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

#include "common/instance_id.hpp"
#include "common/types.hpp"
#include "common/utils.hpp"
#include "fw-update/fw_update_utility.hpp"
#include "requester/handler.hpp"
#include "requester/mctp_endpoint_discovery.hpp"

#include <libpldm/pldm.h>

#include <sdeventplus/event.hpp>

#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wkeyword-macro"
#endif
#define private public
#ifdef __clang__
#pragma clang diagnostic pop
#endif
#include "fw-update/inventory_manager.hpp"
#undef private

#include "requester/test/mock_request.hpp"
#include "test/test_instance_id.hpp"

#include <libpldm/firmware_update.h>

#include <boost/asio/io_context.hpp>
#include <com/nvidia/State/DeviceState/server.hpp>
#include <sdbusplus/asio/object_server.hpp>
#include <xyz/openbmc_project/Logging/Entry/server.hpp>

#include <array>
#include <cerrno>
#include <chrono>
#include <coroutine>
#include <thread>

#include <gtest/gtest.h>

using namespace pldm;
using namespace pldm::fw_update;
using namespace std::chrono;

namespace
{

constexpr size_t getFwParamsPayloadLen = 119;

using DeviceState = sdbusplus::server::com::nvidia::state::DeviceState;

class AsyncDbusObjectServer
{
  public:
    explicit AsyncDbusObjectServer(const char* serviceName)
    {
        connection = std::make_shared<sdbusplus::asio::connection>(
            io, sdbusplus::bus::new_bus());
        connection->request_name(serviceName);
        server = std::make_unique<sdbusplus::asio::object_server>(connection);
        ioThread = std::thread([this] { io.run(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    ~AsyncDbusObjectServer()
    {
        io.stop();
        if (ioThread.joinable())
        {
            ioThread.join();
        }
    }

    boost::asio::io_context io;
    std::shared_ptr<sdbusplus::asio::connection> connection;
    std::unique_ptr<sdbusplus::asio::object_server> server;

  private:
    std::thread ioThread;
};

pldm::fw_update::DeviceStatusMap makeStatusMap(
    DeviceState::DeviceHealth health,
    std::vector<
        std::tuple<pldm::fw_update::DeviceStatusErrorCode,
                   DeviceState::ErrorClass, pldm::fw_update::AdditionalData>>
        errors)
{
    return {{DeviceState::StatusType::Communication,
             std::make_tuple(health, std::move(errors))}};
}

const std::array<uint8_t, sizeof(pldm_msg_hdr) + getFwParamsPayloadLen>
    getFirmwareParametersResp{
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x01, 0x0c,
        0x00, 0x00, 0x44, 0x65, 0x76, 0x69, 0x63, 0x65, 0x56, 0x65, 0x72, 0x31,
        0x2e, 0x30, 0x0a, 0x00, 0x2c, 0x01, 0x14, 0x00, 0x00, 0x00, 0x00, 0x01,
        0x09, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x43, 0x6f, 0x6d, 0x70, 0x31, 0x76, 0x32,
        0x2e, 0x30, 0x10, 0x00, 0x2d, 0x01, 0x1E, 0x00, 0x00, 0x00, 0x00, 0x01,
        0x09, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x43, 0x6f, 0x6d, 0x70, 0x32, 0x76, 0x33,
        0x2e, 0x30};

} // namespace

class InventoryManagerInternalTest : public testing::Test
{
  protected:
    InventoryManagerInternalTest() :
        event(sdeventplus::Event::get_default()), instanceIdDb(),
        reqHandler(nullptr, event, instanceIdDb, false, seconds(0), 0,
                   milliseconds(1))
    {}

    sdeventplus::Event event;
    TestInstanceIdDb instanceIdDb;
    requester::Handler<requester::Request> reqHandler;
    DescriptorMap descriptorMap{};
    DownstreamDescriptorMap downstreamDescriptorMap{};
    ComponentInfoMap componentInfoMap{};
    DownstreamComponentInfoMap downstreamComponentInfoMap{};
};

TEST_F(InventoryManagerInternalTest,
       parseGetFWParametersResponseCreatesInventoryForFirstEndpoint)
{
    bool createCallbackCalled = false;
    bool updateCallbackCalled = false;
    const pldm::eid eid = 8;
    const UUID uuid = "00112233445566778899AABBCCDDEEFF";
    const MctpMedium medium =
        "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe";
    const MctpBinding binding =
        "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe";

    InventoryManager manager(
        nullptr, reqHandler, instanceIdDb,
        [&](pldm::eid callbackEid, UUID callbackUuid, dbus::MctpInterfaces&) {
            createCallbackCalled = true;
            EXPECT_EQ(callbackEid, eid);
            EXPECT_EQ(callbackUuid, uuid);
        },
        [&](pldm::eid, UUID, dbus::MctpInterfaces&) {
            updateCallbackCalled = true;
        },
        nullptr, descriptorMap, downstreamDescriptorMap, componentInfoMap,
        downstreamComponentInfoMap);

    manager.mctpEidMap[eid] = std::make_tuple(uuid, medium, binding);
    dbus::MctpInterfaces mctpInterfaces{{uuid, {}}};
    std::string messageError;
    std::string resolution;
    auto responseMsg =
        reinterpret_cast<const pldm_msg*>(getFirmwareParametersResp.data());

    auto co = manager.parseGetFWParametersResponse(
        eid, responseMsg, getFwParamsPayloadLen, messageError, resolution,
        mctpInterfaces, false);
    stdexec::sync_wait(std::move(co));

    EXPECT_TRUE(createCallbackCalled);
    EXPECT_FALSE(updateCallbackCalled);
    ASSERT_TRUE(manager.mctpInfoMap.contains(uuid));
    EXPECT_EQ(manager.mctpInfoMap.at(uuid).top().eid, eid);
}

TEST_F(InventoryManagerInternalTest,
       parseGetFWParametersResponseUpdatesInventoryForRediscoveredFastestEid)
{
    bool createCallbackCalled = false;
    bool updateCallbackCalled = false;
    const pldm::eid eid = 8;
    const UUID uuid = "00112233445566778899AABBCCDDEEFF";
    const MctpMedium medium =
        "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe";
    const MctpBinding binding =
        "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe";

    InventoryManager manager(
        nullptr, reqHandler, instanceIdDb,
        [&](pldm::eid, UUID, dbus::MctpInterfaces&) {
            createCallbackCalled = true;
        },
        [&](pldm::eid callbackEid, UUID callbackUuid, dbus::MctpInterfaces&) {
            updateCallbackCalled = true;
            EXPECT_EQ(callbackEid, eid);
            EXPECT_EQ(callbackUuid, uuid);
        },
        nullptr, descriptorMap, downstreamDescriptorMap, componentInfoMap,
        downstreamComponentInfoMap);

    manager.mctpEidMap[eid] = std::make_tuple(uuid, medium, binding);
    MCTPEidInfoPriorityQueue queue;
    queue.push({eid, medium, binding});
    manager.mctpInfoMap.emplace(uuid, std::move(queue));
    dbus::MctpInterfaces mctpInterfaces{{uuid, {}}};
    std::string messageError;
    std::string resolution;
    auto responseMsg =
        reinterpret_cast<const pldm_msg*>(getFirmwareParametersResp.data());

    auto co = manager.parseGetFWParametersResponse(
        eid, responseMsg, getFwParamsPayloadLen, messageError, resolution,
        mctpInterfaces, false);
    stdexec::sync_wait(std::move(co));

    EXPECT_FALSE(createCallbackCalled);
    EXPECT_TRUE(updateCallbackCalled);
}

TEST_F(InventoryManagerInternalTest,
       parseGetFWParametersResponseDropsSlowerEndpoint)
{
    const pldm::eid fastEid = 2;
    const pldm::eid slowEid = 7;
    const UUID uuid = "00112233445566778899AABBCCDDEEFF";
    const MctpMedium fastMedium =
        "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe";
    const MctpBinding fastBinding =
        "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe";
    const MctpMedium slowMedium =
        "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.SMBus";
    const MctpBinding slowBinding =
        "xyz.openbmc_project.MCTP.Binding.BindingTypes.SMBus";

    InventoryManager manager(nullptr, reqHandler, instanceIdDb, nullptr,
                             nullptr, nullptr, descriptorMap,
                             downstreamDescriptorMap, componentInfoMap,
                             downstreamComponentInfoMap);

    manager.mctpEidMap[slowEid] =
        std::make_tuple(uuid, slowMedium, slowBinding);
    MCTPEidInfoPriorityQueue queue;
    queue.push({fastEid, fastMedium, fastBinding});
    manager.mctpInfoMap.emplace(uuid, std::move(queue));
    descriptorMap.emplace(
        slowEid, Descriptors{{PLDM_FWUP_IANA_ENTERPRISE_ID,
                              std::vector<uint8_t>{0x01, 0x02, 0x03, 0x04}}});
    componentInfoMap.emplace(slowEid, ComponentInfo{});

    dbus::MctpInterfaces mctpInterfaces{{uuid, {}}};
    std::string messageError;
    std::string resolution;
    auto responseMsg =
        reinterpret_cast<const pldm_msg*>(getFirmwareParametersResp.data());

    auto co = manager.parseGetFWParametersResponse(
        slowEid, responseMsg, getFwParamsPayloadLen, messageError, resolution,
        mctpInterfaces, false);
    stdexec::sync_wait(std::move(co));

    EXPECT_FALSE(descriptorMap.contains(slowEid));
    EXPECT_FALSE(componentInfoMap.contains(slowEid));
    ASSERT_TRUE(manager.mctpInfoMap.contains(uuid));
    EXPECT_EQ(manager.mctpInfoMap.at(uuid).top().eid, fastEid);
}

TEST_F(InventoryManagerInternalTest,
       parseGetFWParametersResponsePromotesFasterEndpoint)
{
    const pldm::eid oldSlowEid = 11;
    const pldm::eid newFastEid = 3;
    const UUID uuid = "00112233445566778899AABBCCDDEEFF";
    const MctpMedium fastMedium =
        "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe";
    const MctpBinding fastBinding =
        "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe";
    const MctpMedium slowMedium =
        "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.SMBus";
    const MctpBinding slowBinding =
        "xyz.openbmc_project.MCTP.Binding.BindingTypes.SMBus";

    InventoryManager manager(nullptr, reqHandler, instanceIdDb, nullptr,
                             nullptr, nullptr, descriptorMap,
                             downstreamDescriptorMap, componentInfoMap,
                             downstreamComponentInfoMap);

    manager.mctpEidMap[newFastEid] =
        std::make_tuple(uuid, fastMedium, fastBinding);
    MCTPEidInfoPriorityQueue queue;
    queue.push({oldSlowEid, slowMedium, slowBinding});
    manager.mctpInfoMap.emplace(uuid, std::move(queue));
    descriptorMap.emplace(
        oldSlowEid,
        Descriptors{{PLDM_FWUP_IANA_ENTERPRISE_ID,
                     std::vector<uint8_t>{0x0A, 0x0B, 0x0C, 0x0D}}});
    componentInfoMap.emplace(oldSlowEid, ComponentInfo{});

    dbus::MctpInterfaces mctpInterfaces{{uuid, {}}};
    std::string messageError;
    std::string resolution;
    auto responseMsg =
        reinterpret_cast<const pldm_msg*>(getFirmwareParametersResp.data());

    auto co = manager.parseGetFWParametersResponse(
        newFastEid, responseMsg, getFwParamsPayloadLen, messageError,
        resolution, mctpInterfaces, false);
    stdexec::sync_wait(std::move(co));

    EXPECT_FALSE(descriptorMap.contains(oldSlowEid));
    EXPECT_FALSE(componentInfoMap.contains(oldSlowEid));
    ASSERT_TRUE(manager.mctpInfoMap.contains(uuid));
    EXPECT_EQ(manager.mctpInfoMap.at(uuid).top().eid, newFastEid);
}

TEST_F(InventoryManagerInternalTest, discoverFDsHandlesEmptyEndpointList)
{
    InventoryManager manager(nullptr, reqHandler, instanceIdDb, nullptr,
                             nullptr, nullptr, descriptorMap,
                             downstreamDescriptorMap, componentInfoMap,
                             downstreamComponentInfoMap);

    MctpInfos mctpInfos{};
    dbus::MctpInterfaces mctpInterfaces{};

    manager.discoverFDs(mctpInfos, mctpInterfaces);
    ASSERT_TRUE(manager.discoverFDsTaskHandle.has_value());
    stdexec::sync_wait(manager.discoverFDsTaskHandle->first.on_empty());

    manager.discoverFDs(mctpInfos, mctpInterfaces);
    ASSERT_TRUE(manager.discoverFDsTaskHandle.has_value());
    stdexec::sync_wait(manager.discoverFDsTaskHandle->first.on_empty());
}

TEST_F(InventoryManagerInternalTest, discoverFDsReturnsEarlyWhenTaskPending)
{
    InventoryManager manager(nullptr, reqHandler, instanceIdDb, nullptr,
                             nullptr, nullptr, descriptorMap,
                             downstreamDescriptorMap, componentInfoMap,
                             downstreamComponentInfoMap);

    manager.discoverFDsTaskHandle.emplace();
    MctpInfos mctpInfos{};
    dbus::MctpInterfaces mctpInterfaces{};

    manager.discoverFDs(mctpInfos, mctpInterfaces);

    ASSERT_TRUE(manager.discoverFDsTaskHandle.has_value());
    auto& [scope, rcOpt] = *manager.discoverFDsTaskHandle;
    (void)scope;
    EXPECT_FALSE(rcOpt.has_value());
}

TEST_F(InventoryManagerInternalTest, discoverFDsResetsCompletedTaskHandle)
{
    InventoryManager manager(nullptr, reqHandler, instanceIdDb, nullptr,
                             nullptr, nullptr, descriptorMap,
                             downstreamDescriptorMap, componentInfoMap,
                             downstreamComponentInfoMap);

    auto& [scope, rcOpt] = manager.discoverFDsTaskHandle.emplace();
    (void)scope;
    rcOpt.emplace(PLDM_SUCCESS);

    MctpInfos mctpInfos{};
    dbus::MctpInterfaces mctpInterfaces{};
    manager.discoverFDs(mctpInfos, mctpInterfaces);

    ASSERT_TRUE(manager.discoverFDsTaskHandle.has_value());
    stdexec::sync_wait(manager.discoverFDsTaskHandle->first.on_empty());
}

TEST_F(InventoryManagerInternalTest, discoverFDsTaskPopsQueuedEntry)
{
    InventoryManager manager(nullptr, reqHandler, instanceIdDb, nullptr,
                             nullptr, nullptr, descriptorMap,
                             downstreamDescriptorMap, componentInfoMap,
                             downstreamComponentInfoMap);

    manager.queuedMctpInfos.emplace(MctpInfos{}, dbus::MctpInterfaces{});
    auto co = manager.discoverFDsTask();
    stdexec::sync_wait(std::move(co));

    EXPECT_TRUE(manager.queuedMctpInfos.empty());
}

// An exception thrown while discovering an endpoint (here forced via
// instance-id exhaustion, but representative of e.g. an inventory callback
// re-registering a preserved D-Bus object) must be contained by
// discoverFDsTask. Without containment the exception reaches the stdexec
// start_detached receiver, which calls std::terminate() and aborts pldmd
// ("terminate called without an active exception"). The failing batch must
// still be drained so discovery can make progress on the next signal.
TEST_F(InventoryManagerInternalTest, discoverFDsTaskContainsDiscoveryExceptions)
{
    const pldm::eid eid = 9;
    const UUID uuid = "00112233445566778899AABBCCDDEEFF";
    const MctpMedium medium =
        "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe";
    const MctpBinding binding =
        "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe";

    InventoryManager manager(nullptr, reqHandler, instanceIdDb, nullptr,
                             nullptr, nullptr, descriptorMap,
                             downstreamDescriptorMap, componentInfoMap,
                             downstreamComponentInfoMap);

    // Exhaust every instance ID for this EID so the first PLDM request issued
    // by startFirmwareDiscoveryFlow throws pldm::InstanceIdError.
    for (uintmax_t i = 0; i < pldmMaxInstanceIds; ++i)
    {
        auto id = instanceIdDb.next(eid);
        ASSERT_TRUE(id.has_value());
    }

    MctpInfos mctpInfos{MctpInfo{eid, uuid, medium, NetworkId{1},
                                 MctpInfoName{}, binding, LocalEid{}}};
    manager.queuedMctpInfos.emplace(mctpInfos, dbus::MctpInterfaces{});

    // Must not propagate (no std::terminate), and the batch must be drained.
    EXPECT_NO_THROW(stdexec::sync_wait(manager.discoverFDsTask()));
    EXPECT_TRUE(manager.queuedMctpInfos.empty());
}

TEST_F(InventoryManagerInternalTest, cleanUpResourcesErasesTrackedMaps)
{
    const pldm::eid eid = 33;
    const UUID uuid = "00112233445566778899AABBCCDDEEFF";
    const MctpMedium medium =
        "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe";
    const MctpBinding binding =
        "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe";

    InventoryManager manager(nullptr, reqHandler, instanceIdDb, nullptr,
                             nullptr, nullptr, descriptorMap,
                             downstreamDescriptorMap, componentInfoMap,
                             downstreamComponentInfoMap);

    manager.mctpEidMap[eid] = std::make_tuple(uuid, medium, binding);
    descriptorMap.emplace(
        eid, Descriptors{{PLDM_FWUP_IANA_ENTERPRISE_ID,
                          std::vector<uint8_t>{0x01, 0x02, 0x03, 0x04}}});

    manager.cleanUpResources(eid);

    EXPECT_FALSE(manager.mctpEidMap.contains(eid));
    EXPECT_FALSE(descriptorMap.contains(eid));
}

TEST_F(InventoryManagerInternalTest, logDeviceStatusErrorsReturnsFalse)
{
    InventoryManager manager(nullptr, reqHandler, instanceIdDb, nullptr,
                             nullptr, nullptr, descriptorMap,
                             downstreamDescriptorMap, componentInfoMap,
                             downstreamComponentInfoMap);

    EXPECT_FALSE(manager.logDeviceStatusErrors(1));
}

TEST_F(InventoryManagerInternalTest,
       logDeviceStatusErrorsReturnsTrueWhenDeviceStatusContainsErrors)
{
    AsyncDbusObjectServer loggingService("xyz.openbmc_project.Logging");
    auto statusIface = loggingService.server->add_interface(
        "/com/nvidia/state/device_status/8", "com.nvidia.State.DeviceState");
    statusIface->register_property(
        "DeviceStatus",
        makeStatusMap(DeviceState::DeviceHealth::Degraded,
                      {{7,
                        DeviceState::ErrorClass::MCTP,
                        {{"REDFISH_MESSAGE_ID", "Update.1.0.TransferFailed"},
                         {"REDFISH_MESSAGE_ARGS", "GPU8, 1.2.3"}}},
                       {8,
                        DeviceState::ErrorClass::Recovery,
                        {{"REDFISH_MESSAGE_ID", "Update.1.0.AwaitToActivate"},
                         {"REDFISH_MESSAGE_ARGS", "GPU8, 2.0"}}}}));
    statusIface->initialize();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    InventoryManager manager(nullptr, reqHandler, instanceIdDb, nullptr,
                             nullptr, nullptr, descriptorMap,
                             downstreamDescriptorMap, componentInfoMap,
                             downstreamComponentInfoMap);

    EXPECT_TRUE(manager.logDeviceStatusErrors(8, true, "CoverageFW"));
}

namespace
{

using LogLevel = sdbusplus::xyz::openbmc_project::Logging::server::Entry::Level;

std::string levelString(LogLevel level)
{
    return sdbusplus::xyz::openbmc_project::Logging::server::convertForMessage(
        level);
}

constexpr auto firmwareInRecoveryId = "NvidiaUpdate.1.0.FirmwareInRecovery";
constexpr auto resourceErrorsId = "ResourceEvent.1.0.ResourceErrorsDetected";

// Severity of the recorded FWUpdate log entry carrying messageId, or an
// empty string when no such entry was recorded.
std::string recordedSeverity(
    const std::vector<pldm::utils::RecordedLoggingCall>& calls,
    const std::string& messageId)
{
    for (const auto& call : calls)
    {
        auto idIt = call.additionalData.find("REDFISH_MESSAGE_ID");
        auto nsIt = call.additionalData.find("namespace");
        if (idIt != call.additionalData.end() && idIt->second == messageId &&
            nsIt != call.additionalData.end() && nsIt->second == "FWUpdate")
        {
            return call.severity;
        }
    }
    return {};
}

// Publishes a DeviceStatus for eid holding a FirmwareInRecovery entry (as
// fw-status commits for a device in recovery) next to an MCTP error.
std::shared_ptr<sdbusplus::asio::dbus_interface> publishRecoveryDeviceStatus(
    AsyncDbusObjectServer& loggingService, pldm::eid eid)
{
    auto statusIface = loggingService.server->add_interface(
        "/com/nvidia/state/device_status/" + std::to_string(eid),
        "com.nvidia.State.DeviceState");
    statusIface->register_property(
        "DeviceStatus",
        makeStatusMap(
            DeviceState::DeviceHealth::Degraded,
            {{1,
              DeviceState::ErrorClass::Recovery,
              {{"REDFISH_MESSAGE_ID", firmwareInRecoveryId},
               {"REDFISH_MESSAGE_ARGS", "HGX_SBIOS_FMC_0"},
               {"REDFISH_RESOLUTION", "Perform device FW recovery"}}},
             {2,
              DeviceState::ErrorClass::MCTP,
              {{"REDFISH_MESSAGE_ID", resourceErrorsId},
               {"REDFISH_MESSAGE_ARGS", "HGX_CPU_0, unreachable"}}}}));
    statusIface->initialize();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    return statusIface;
}

} // namespace

// nvbug 6980417: the update-time refresh of an endpoint that is in recovery
// (so unreachable over PLDM) replays its DeviceStatus onto the FWUpdate task.
// The replayed severity follows isTarget: a request without Targets refreshes
// every endpoint as a non-target and must report the recovery precondition
// Informational, so the partial update proceeds without a Critical task. A
// named target, and pre-update validation, keep Critical.
TEST_F(InventoryManagerInternalTest,
       refreshSingleEndpointReplaysRecoveryStatusBySeverityOfTarget)
{
    constexpr pldm::eid eid = 14;
    const UUID uuid = "00112233445566778899AABBCCDDEEFF";
    const MctpMedium medium =
        "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.USB";
    const MctpBinding binding =
        "xyz.openbmc_project.MCTP.Binding.BindingTypes.USB";
    AsyncDbusObjectServer loggingService("xyz.openbmc_project.Logging");
    auto statusIface = publishRecoveryDeviceStatus(loggingService, eid);

    InventoryManager manager(nullptr, reqHandler, instanceIdDb, nullptr,
                             nullptr, nullptr, descriptorMap,
                             downstreamDescriptorMap, componentInfoMap,
                             downstreamComponentInfoMap);
    auto& conn =
        pldm::utils::RecordingAsioConnectionProvider::getAsioConnection();
    dbus::MctpInterfaces mctpInterfaces;

    auto refreshUnreachable = [&](bool isTarget, bool logCritical) {
        manager.mctpEidMap[eid] = std::make_tuple(uuid, medium, binding);
        descriptorMap.emplace(
            eid, Descriptors{{PLDM_FWUP_IANA_ENTERPRISE_ID,
                              std::vector<uint8_t>{0x0A, 0x0B, 0x0C, 0x0D}}});
        conn->reset();
        auto refresh = manager.refreshSingleEndpoint(eid, mctpInterfaces,
                                                     isTarget, logCritical);
        auto rc = stdexec::sync_wait(std::move(refresh));
        ASSERT_TRUE(rc.has_value());
        EXPECT_NE(std::get<0>(rc.value()), PLDM_SUCCESS);
        EXPECT_FALSE(descriptorMap.contains(eid));
    };

    // Request without Targets (the Vera recovery package flow): not a
    // target, so the replayed entries are Informational.
    refreshUnreachable(false, false);
    ASSERT_EQ(conn->loggingCalls.size(), 2U);
    EXPECT_EQ(recordedSeverity(conn->loggingCalls, firmwareInRecoveryId),
              levelString(LogLevel::Informational));
    EXPECT_EQ(recordedSeverity(conn->loggingCalls, resourceErrorsId),
              levelString(LogLevel::Informational));

    // The request named this device: a Critical the caller asked for.
    refreshUnreachable(true, false);
    ASSERT_EQ(conn->loggingCalls.size(), 2U);
    EXPECT_EQ(recordedSeverity(conn->loggingCalls, firmwareInRecoveryId),
              levelString(LogLevel::Critical));
    EXPECT_EQ(recordedSeverity(conn->loggingCalls, resourceErrorsId),
              levelString(LogLevel::Critical));

    // Pre-update validation rejects the whole request: Critical even though
    // the endpoint is not a named target.
    refreshUnreachable(false, true);
    EXPECT_EQ(recordedSeverity(conn->loggingCalls, firmwareInRecoveryId),
              levelString(LogLevel::Critical));
}

TEST_F(InventoryManagerInternalTest,
       logDiscoveryFailedMessageWithoutMatchKeepsStateUnchanged)
{
    const pldm::eid eid = 42;
    const UUID uuid = "00112233445566778899AABBCCDDEEFF";
    const MctpMedium medium =
        "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe";
    const MctpBinding binding =
        "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe";

    InventoryManager manager(nullptr, reqHandler, instanceIdDb, nullptr,
                             nullptr, nullptr, descriptorMap,
                             downstreamDescriptorMap, componentInfoMap,
                             downstreamComponentInfoMap);
    manager.mctpEidMap[eid] = std::make_tuple(uuid, medium, binding);
    dbus::MctpInterfaces mctpInterfaces{{uuid, {}}};

    manager.logDiscoveryFailedMessage(
        eid, "test-message",
        "Retry firmware update operation, if problem persists.", mctpInterfaces,
        "FWUpdate", false);

    EXPECT_TRUE(manager.mctpEidMap.contains(eid));
}

TEST_F(InventoryManagerInternalTest,
       logDiscoveryFailedMessageWithResolvedNameLogs)
{
    const pldm::eid eid = 52;
    const UUID uuid = "00112233445566778899AABBCCDDEEFF";
    const MctpMedium medium =
        "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe";
    const MctpBinding binding =
        "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe";

    InventoryManager manager(nullptr, reqHandler, instanceIdDb, nullptr,
                             nullptr, nullptr, descriptorMap,
                             downstreamDescriptorMap, componentInfoMap,
                             downstreamComponentInfoMap);
    manager.mctpEidMap[eid] = std::make_tuple(uuid, medium, binding);
    manager.firmwareDeviceNameMap[eid] = "HGX_ERoT_BMC_0";
    dbus::MctpInterfaces mctpInterfaces{{uuid, {}}};

    // The EM-resolved device name path logs a named entry.
    EXPECT_NO_THROW(manager.logDiscoveryFailedMessage(
        eid, "test-message",
        "Retry firmware update operation, if problem persists.", mctpInterfaces,
        "FWUpdate", false));
}

TEST(InventoryManagerHeaderInternalTest,
     mctpEidInfoOperatorLessUsesBindingPriorityOnEqualMedium)
{
    const MctpMedium medium =
        "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe";
    MctpEidInfo fastBinding{
        1, medium, "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe"};
    MctpEidInfo slowBinding{
        2, medium, "xyz.openbmc_project.MCTP.Binding.BindingTypes.SMBus"};

    EXPECT_TRUE(slowBinding < fastBinding);
    EXPECT_FALSE(fastBinding < slowBinding);
}

// MctpEidInfo::operator< must tolerate empty or unrecognized medium/binding
// strings without throwing; unknown values rank below any known value so a
// priority_queue keeps known entries on top.
TEST(InventoryManagerHeaderInternalTest,
     mctpEidInfoOperatorLessUnknownMediumOrBindingDoesNotThrow)
{
    const MctpMedium pcieMedium =
        "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe";
    const MctpBinding pcieBinding =
        "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe";

    MctpEidInfo known{1, pcieMedium, pcieBinding};
    MctpEidInfo emptyMediumBinding{2, "", ""};
    MctpEidInfo unknownMedium{
        3, "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.NotARealMedium",
        pcieBinding};
    MctpEidInfo unknownBinding{
        4, pcieMedium,
        "xyz.openbmc_project.MCTP.Binding.BindingTypes.NotARealBinding"};

    // Unknown values must never throw and must compare as lower priority.
    EXPECT_NO_THROW({
        EXPECT_TRUE(emptyMediumBinding < known);
        EXPECT_FALSE(known < emptyMediumBinding);
        EXPECT_TRUE(unknownMedium < known);
        EXPECT_FALSE(known < unknownMedium);
        EXPECT_TRUE(unknownBinding < known);
        EXPECT_FALSE(known < unknownBinding);
    });

    // priority_queue uses operator<; pushing entries with unknown values must
    // not blow up the queue.
    EXPECT_NO_THROW({
        std::priority_queue<MctpEidInfo> queue;
        queue.push(emptyMediumBinding);
        queue.push(known);
        queue.push(unknownMedium);
        queue.push(unknownBinding);
        // The known (PCIe/PCIe) entry has the highest priority and should be
        // the first popped from the priority queue.
        ASSERT_FALSE(queue.empty());
        EXPECT_EQ(queue.top().eid, 1);
    });
}

TEST(InventoryManagerHeaderInternalTest,
     mctpEidInfoOperatorLessUsesMediumPriorityWhenMediumsDiffer)
{
    MctpEidInfo fastMedium{
        1, "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe",
        "xyz.openbmc_project.MCTP.Binding.BindingTypes.SMBus"};
    MctpEidInfo slowMedium{
        2, "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.SMBus",
        "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe"};

    EXPECT_TRUE(slowMedium < fastMedium);
    EXPECT_FALSE(fastMedium < slowMedium);
}

TEST(InventoryManagerHeaderInternalTest,
     mctpEidInfoPriorityQueueKeepsFastestEndpointOnTop)
{
    MCTPEidInfoPriorityQueue queue;

    queue.push({3, "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.SMBus",
                "xyz.openbmc_project.MCTP.Binding.BindingTypes.SMBus"});
    queue.push({2, "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe",
                "xyz.openbmc_project.MCTP.Binding.BindingTypes.SMBus"});
    queue.push({1, "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe",
                "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe"});

    ASSERT_FALSE(queue.empty());
    EXPECT_EQ(queue.top().eid, 1);
}

TEST(InventoryManagerHeaderInternalTest,
     mctpEidInfoOperatorLessTreatsEqualMediumAndBindingAsEquivalent)
{
    const MctpMedium medium =
        "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe";
    const MctpBinding binding =
        "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe";
    MctpEidInfo lhs{1, medium, binding};
    MctpEidInfo rhs{2, medium, binding};

    EXPECT_FALSE(lhs < rhs);
    EXPECT_FALSE(rhs < lhs);
}

TEST(InventoryManagerHeaderInternalTest,
     mctpEidInfoPriorityQueueBeginEndCoverEmptyAndFilledQueues)
{
    MCTPEidInfoPriorityQueue queue;
    EXPECT_EQ(std::distance(queue.begin(), queue.end()), 0);

    queue.push({4, "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.SMBus",
                "xyz.openbmc_project.MCTP.Binding.BindingTypes.SMBus"});
    queue.push({5, "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe",
                "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe"});

    const auto count = std::distance(queue.begin(), queue.end());
    EXPECT_EQ(count, 2);
}

TEST_F(InventoryManagerInternalTest,
       destructorHandlesTrackedCoroutineHandlesCoverage)
{
    EXPECT_NO_THROW({
        InventoryManager manager(nullptr, reqHandler, instanceIdDb, nullptr,
                                 nullptr, nullptr, descriptorMap,
                                 downstreamDescriptorMap, componentInfoMap,
                                 downstreamComponentInfoMap);

        manager.inventoryCoRoutineHandlers.emplace(8, std::noop_coroutine());
        manager.inventoryCoRoutineHandlers.emplace(9, std::noop_coroutine());
    });
}

TEST_F(InventoryManagerInternalTest,
       parseGetFWParametersResponseWithoutEidMappingSkipsDiscoveryCallbacks)
{
    bool createCallbackCalled = false;
    bool updateCallbackCalled = false;

    InventoryManager manager(
        nullptr, reqHandler, instanceIdDb,
        [&](pldm::eid, UUID, dbus::MctpInterfaces&) {
            createCallbackCalled = true;
        },
        [&](pldm::eid, UUID, dbus::MctpInterfaces&) {
            updateCallbackCalled = true;
        },
        nullptr, descriptorMap, downstreamDescriptorMap, componentInfoMap,
        downstreamComponentInfoMap);

    std::string messageError;
    std::string resolution;
    dbus::MctpInterfaces mctpInterfaces;
    auto responseMsg =
        reinterpret_cast<const pldm_msg*>(getFirmwareParametersResp.data());

    auto co = manager.parseGetFWParametersResponse(
        99, responseMsg, getFwParamsPayloadLen, messageError, resolution,
        mctpInterfaces, false);
    stdexec::sync_wait(std::move(co));

    EXPECT_FALSE(createCallbackCalled);
    EXPECT_FALSE(updateCallbackCalled);
    EXPECT_TRUE(componentInfoMap.contains(99));
    EXPECT_TRUE(manager.mctpInfoMap.empty());
}

TEST_F(InventoryManagerInternalTest,
       parseGetFWParametersResponseRefreshOnlySkipsInventoryCallbacks)
{
    bool createCallbackCalled = false;
    bool updateCallbackCalled = false;
    const pldm::eid eid = 12;
    const UUID uuid = "00112233445566778899AABBCCDDEEFF";
    const MctpMedium medium =
        "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe";
    const MctpBinding binding =
        "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe";

    InventoryManager manager(
        nullptr, reqHandler, instanceIdDb,
        [&](pldm::eid, UUID, dbus::MctpInterfaces&) {
            createCallbackCalled = true;
        },
        [&](pldm::eid, UUID, dbus::MctpInterfaces&) {
            updateCallbackCalled = true;
        },
        nullptr, descriptorMap, downstreamDescriptorMap, componentInfoMap,
        downstreamComponentInfoMap);

    manager.mctpEidMap[eid] = std::make_tuple(uuid, medium, binding);
    std::string messageError;
    std::string resolution;
    dbus::MctpInterfaces mctpInterfaces;
    auto responseMsg =
        reinterpret_cast<const pldm_msg*>(getFirmwareParametersResp.data());

    auto co = manager.parseGetFWParametersResponse(
        eid, responseMsg, getFwParamsPayloadLen, messageError, resolution,
        mctpInterfaces, true);
    stdexec::sync_wait(std::move(co));

    EXPECT_FALSE(createCallbackCalled);
    EXPECT_FALSE(updateCallbackCalled);
    EXPECT_TRUE(componentInfoMap.contains(eid));
    EXPECT_TRUE(manager.mctpInfoMap.empty());
}

TEST_F(InventoryManagerInternalTest,
       parseGetFWParametersResponseFirstEndpointWithoutCreateCallback)
{
    const pldm::eid eid = 13;
    const UUID uuid = "00112233445566778899AABBCCDDEEFF";
    const MctpMedium medium =
        "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe";
    const MctpBinding binding =
        "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe";

    InventoryManager manager(nullptr, reqHandler, instanceIdDb, nullptr,
                             nullptr, nullptr, descriptorMap,
                             downstreamDescriptorMap, componentInfoMap,
                             downstreamComponentInfoMap);

    manager.mctpEidMap[eid] = std::make_tuple(uuid, medium, binding);
    std::string messageError;
    std::string resolution;
    dbus::MctpInterfaces mctpInterfaces;
    auto responseMsg =
        reinterpret_cast<const pldm_msg*>(getFirmwareParametersResp.data());

    auto co = manager.parseGetFWParametersResponse(
        eid, responseMsg, getFwParamsPayloadLen, messageError, resolution,
        mctpInterfaces, false);
    stdexec::sync_wait(std::move(co));

    ASSERT_TRUE(manager.mctpInfoMap.contains(uuid));
    EXPECT_EQ(manager.mctpInfoMap.at(uuid).top().eid, eid);
}

TEST_F(InventoryManagerInternalTest,
       parseGetFWParametersResponseRediscoveryWithoutUpdateCallback)
{
    const pldm::eid eid = 14;
    const UUID uuid = "00112233445566778899AABBCCDDEEFF";
    const MctpMedium medium =
        "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe";
    const MctpBinding binding =
        "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe";

    InventoryManager manager(nullptr, reqHandler, instanceIdDb, nullptr,
                             nullptr, nullptr, descriptorMap,
                             downstreamDescriptorMap, componentInfoMap,
                             downstreamComponentInfoMap);

    manager.mctpEidMap[eid] = std::make_tuple(uuid, medium, binding);
    MCTPEidInfoPriorityQueue queue;
    queue.push({eid, medium, binding});
    manager.mctpInfoMap.emplace(uuid, std::move(queue));

    std::string messageError;
    std::string resolution;
    dbus::MctpInterfaces mctpInterfaces;
    auto responseMsg =
        reinterpret_cast<const pldm_msg*>(getFirmwareParametersResp.data());

    auto co = manager.parseGetFWParametersResponse(
        eid, responseMsg, getFwParamsPayloadLen, messageError, resolution,
        mctpInterfaces, false);
    stdexec::sync_wait(std::move(co));

    ASSERT_TRUE(manager.mctpInfoMap.contains(uuid));
    EXPECT_EQ(manager.mctpInfoMap.at(uuid).top().eid, eid);
}

TEST_F(InventoryManagerInternalTest, transportWrapperPathsReturnErrors)
{
    InventoryManager manager(nullptr, reqHandler, instanceIdDb, nullptr,
                             nullptr, nullptr, descriptorMap,
                             downstreamDescriptorMap, componentInfoMap,
                             downstreamComponentInfoMap);

    uint64_t supportedTypes = 0;
    auto getTypes = manager.getPLDMTypes(1, supportedTypes);
    auto getTypesRc = stdexec::sync_wait(std::move(getTypes));
    ASSERT_TRUE(getTypesRc.has_value());
    EXPECT_NE(std::get<0>(getTypesRc.value()), PLDM_SUCCESS);

    std::string messageError;
    std::string resolution;
    dbus::MctpInterfaces mctpInterfaces;

    auto queryDevice =
        manager.queryDeviceIdentifiers(1, messageError, resolution);
    auto queryDeviceRc = stdexec::sync_wait(std::move(queryDevice));
    ASSERT_TRUE(queryDeviceRc.has_value());
    EXPECT_NE(std::get<0>(queryDeviceRc.value()), PLDM_SUCCESS);

    auto getFwParams = manager.getFirmwareParameters(
        1, messageError, resolution, mctpInterfaces);
    auto getFwParamsRc = stdexec::sync_wait(std::move(getFwParams));
    ASSERT_TRUE(getFwParamsRc.has_value());
    EXPECT_NE(std::get<0>(getFwParamsRc.value()), PLDM_SUCCESS);

    auto startDiscovery = manager.startFirmwareDiscoveryFlow(1, mctpInterfaces);
    auto startDiscoveryRc = stdexec::sync_wait(std::move(startDiscovery));
    ASSERT_TRUE(startDiscoveryRc.has_value());
    EXPECT_NE(std::get<0>(startDiscoveryRc.value()), PLDM_SUCCESS);

    auto queryDownstream = manager.queryDownstreamDevices(1);
    auto queryDownstreamRc = stdexec::sync_wait(std::move(queryDownstream));
    ASSERT_TRUE(queryDownstreamRc.has_value());
    EXPECT_NE(std::get<0>(queryDownstreamRc.value()), PLDM_SUCCESS);

    auto queryDownstreamIds =
        manager.queryDownstreamIdentifiers(1, 0, PLDM_GET_FIRSTPART);
    auto queryDownstreamIdsRc =
        stdexec::sync_wait(std::move(queryDownstreamIds));
    ASSERT_TRUE(queryDownstreamIdsRc.has_value());
    EXPECT_NE(std::get<0>(queryDownstreamIdsRc.value()), PLDM_SUCCESS);

    auto getDownstreamFw =
        manager.getDownstreamFirmwareParameters(1, 0, PLDM_GET_FIRSTPART);
    auto getDownstreamFwRc = stdexec::sync_wait(std::move(getDownstreamFw));
    ASSERT_TRUE(getDownstreamFwRc.has_value());
    EXPECT_NE(std::get<0>(getDownstreamFwRc.value()), PLDM_SUCCESS);
}

TEST_F(InventoryManagerInternalTest, activeVersionAndRefreshPathsReturnErrors)
{
    const pldm::eid eid = 21;
    const UUID uuid = "00112233445566778899AABBCCDDEEFF";
    const MctpMedium medium =
        "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe";
    const MctpBinding binding =
        "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe";

    InventoryManager manager(nullptr, reqHandler, instanceIdDb, nullptr,
                             nullptr, nullptr, descriptorMap,
                             downstreamDescriptorMap, componentInfoMap,
                             downstreamComponentInfoMap);
    manager.mctpEidMap[eid] = std::make_tuple(uuid, medium, binding);
    descriptorMap.emplace(
        eid, Descriptors{{PLDM_FWUP_IANA_ENTERPRISE_ID,
                          std::vector<uint8_t>{0x0A, 0x0B, 0x0C, 0x0D}}});
    componentInfoMap.emplace(eid, ComponentInfo{});

    bool callbackCalled = false;
    dbus::MctpInterfaces mctpInterfaces;
    auto getActive = manager.getActiveFirmwareVersion(
        eid, mctpInterfaces, [&](pldm::eid) { callbackCalled = true; });
    auto getActiveRc = stdexec::sync_wait(std::move(getActive));
    ASSERT_TRUE(getActiveRc.has_value());
    EXPECT_NE(std::get<0>(getActiveRc.value()), PLDM_SUCCESS);
    EXPECT_FALSE(callbackCalled);

    // initiateGetActiveFirmwareVersion returns early for unknown EIDs
    const pldm::eid unknownEid = 99;
    auto initiate = manager.initiateGetActiveFirmwareVersion(
        unknownEid, [&](pldm::eid) { callbackCalled = true; });
    auto initiateRc = stdexec::sync_wait(std::move(initiate));
    ASSERT_TRUE(initiateRc.has_value());
    EXPECT_EQ(std::get<0>(initiateRc.value()), PLDM_SUCCESS);
    EXPECT_FALSE(callbackCalled);

    auto refresh = manager.refreshSingleEndpoint(eid, mctpInterfaces, true);
    auto refreshRc = stdexec::sync_wait(std::move(refresh));
    ASSERT_TRUE(refreshRc.has_value());
    EXPECT_NE(std::get<0>(refreshRc.value()), PLDM_SUCCESS);
    EXPECT_FALSE(descriptorMap.contains(eid));
    EXPECT_FALSE(componentInfoMap.contains(eid));
}

TEST_F(InventoryManagerInternalTest, downstreamParserErrorPaths)
{
    InventoryManager manager(nullptr, reqHandler, instanceIdDb, nullptr,
                             nullptr, nullptr, descriptorMap,
                             downstreamDescriptorMap, componentInfoMap,
                             downstreamComponentInfoMap);

    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) + 1> invalidResp{
        0x00, 0x00, 0x00, 0x01};
    const auto* response =
        reinterpret_cast<const pldm_msg*>(invalidResp.data());

    auto parseDownstream =
        manager.parseQueryDownstreamDevicesResponse(1, response, 1);
    auto parseDownstreamRc = stdexec::sync_wait(std::move(parseDownstream));
    ASSERT_TRUE(parseDownstreamRc.has_value());
    EXPECT_NE(std::get<0>(parseDownstreamRc.value()), PLDM_SUCCESS);

    auto parseFw =
        manager.parseGetDownstreamFirmwareParametersResponse(1, response, 1);
    auto parseFwRc = stdexec::sync_wait(std::move(parseFw));
    ASSERT_TRUE(parseFwRc.has_value());
    EXPECT_NE(std::get<0>(parseFwRc.value()), PLDM_SUCCESS);
}

// DSP0267 Table 15: an FDP that does not support downstream updates
// (DownstreamDeviceUpdateSupported = 0) may still report inventory on the
// devices it proxies, so this branch must still send
// GetDownstreamFirmwareParameters rather than dropping the inventory
// silently. Proven here by exhausting the EID's instance IDs first so that
// the request this branch is expected to issue throws InstanceIdError; a
// no-op branch would return PLDM_SUCCESS without throwing.
TEST_F(InventoryManagerInternalTest,
       downstreamDeviceUpdateNotSupportedStillFetchesFirmwareParameters)
{
    const pldm::eid eid = 12;

    InventoryManager manager(nullptr, reqHandler, instanceIdDb, nullptr,
                             nullptr, nullptr, descriptorMap,
                             downstreamDescriptorMap, componentInfoMap,
                             downstreamComponentInfoMap);

    for (uintmax_t i = 0; i < pldmMaxInstanceIds; ++i)
    {
        auto id = instanceIdDb.next(eid);
        ASSERT_TRUE(id.has_value());
    }

    // completion_code = PLDM_SUCCESS, downstream_device_update_supported =
    // PLDM_FWUP_DOWNSTREAM_DEVICE_UPDATE_NOT_SUPPORTED,
    // number_of_downstream_devices = 1 (this branch is only reached at all
    // when the FDP actually reports proxying something), remaining fields 0.
    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) + 10> resp{
        0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    const auto* response = reinterpret_cast<const pldm_msg*>(resp.data());

    EXPECT_THROW(stdexec::sync_wait(manager.parseQueryDownstreamDevicesResponse(
                     eid, response, 10)),
                 pldm::InstanceIdError);
}

// Code review on MR 2818: onlineMctpEndpoint() only called
// updateFWInventory(), which refreshes direct firmware versions but never
// re-runs downstream discovery, so a proxy that changes its downstream set
// while coming back online could keep stale/missing downstream inventory
// until an unrelated full discovery happened. refreshDownstreamInventory()
// is the public entry point Manager::onlineMctpEndpoint() now calls to close
// that gap. Proven the same way as the sibling test above: exhaust the EID's
// instance IDs first so the QueryDownstreamDevices request this method is
// expected to issue throws InstanceIdError; a no-op would return
// PLDM_SUCCESS without throwing.
TEST_F(InventoryManagerInternalTest,
       refreshDownstreamInventoryIssuesQueryDownstreamDevices)
{
    const pldm::eid eid = 13;

    InventoryManager manager(nullptr, reqHandler, instanceIdDb, nullptr,
                             nullptr, nullptr, descriptorMap,
                             downstreamDescriptorMap, componentInfoMap,
                             downstreamComponentInfoMap);

    for (uintmax_t i = 0; i < pldmMaxInstanceIds; ++i)
    {
        auto id = instanceIdDb.next(eid);
        ASSERT_TRUE(id.has_value());
    }

    EXPECT_THROW(stdexec::sync_wait(manager.refreshDownstreamInventory(eid)),
                 pldm::InstanceIdError);
}

#ifdef OEM_NVIDIA
namespace
{
class UnreachableInventoryTransport : public PldmTransport
{
  public:
    UnreachableInventoryTransport() : PldmTransport(NoInit{}) {}

    pldm_requester_rc_t sendMsg(pldm_tid_t, const void*, size_t) override
    {
        errno = EHOSTUNREACH;
        return static_cast<pldm_requester_rc_t>(-1);
    }
};
} // namespace

TEST_F(InventoryManagerInternalTest,
       refreshSendFailureReportsOneTransportCauseWithSelectedSeverity)
{
    constexpr mctp_eid_t eid = 13;
    AsyncDbusObjectServer loggingService("xyz.openbmc_project.Logging");
    auto statusIface = loggingService.server->add_interface(
        "/com/nvidia/state/device_status/13", "com.nvidia.State.DeviceState");
    statusIface->register_property(
        "DeviceStatus", makeStatusMap(DeviceState::DeviceHealth::Healthy, {}));
    statusIface->initialize();
    std::this_thread::sleep_for(milliseconds(50));
    UnreachableInventoryTransport transport;
    requester::Handler<requester::Request> handler(
        &transport, event, instanceIdDb, false, seconds(1), 0, milliseconds(1));
    InventoryManager manager(nullptr, handler, instanceIdDb, nullptr, nullptr,
                             nullptr, descriptorMap, downstreamDescriptorMap,
                             componentInfoMap, downstreamComponentInfoMap);
    manager.setDeviceNameCallback([](mctp_eid_t) { return "Device13"; });
    auto& connection =
        utils::RecordingAsioConnectionProvider::getAsioConnection();
    dbus::MctpInterfaces interfaces;
    for (const auto& [isTarget, validation] :
         {std::pair{false, false}, std::pair{true, false},
          std::pair{false, true}})
    {
        SCOPED_TRACE(isTarget);
        SCOPED_TRACE(validation);
        connection->reset();
        auto result = stdexec::sync_wait(manager.refreshSingleEndpoint(
            eid, interfaces, isTarget, validation));
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(std::get<0>(*result), PLDM_REQUESTER_MCTP_TRANSPORT_ERROR);
        ASSERT_EQ(connection->loggingCalls.size(), 1U);
        const auto& call = connection->loggingCalls.front();
        EXPECT_EQ(call.additionalData.at("REDFISH_MESSAGE_ID"),
                  "NvidiaResourceEvent.1.0.DeviceDriverErrorsDetected");
        EXPECT_NE(call.additionalData.at("REDFISH_MESSAGE_ARGS")
                      .find("QueryDeviceIdentifiers"),
                  std::string::npos);
        EXPECT_EQ(call.severity, levelString(isTarget || validation
                                                 ? LogLevel::Critical
                                                 : LogLevel::Informational));
        EXPECT_FALSE(handler.hasTransportError(eid));
        EXPECT_FALSE(descriptorMap.contains(eid));

        // The second inventory command uses the same reporting boundary.
        connection->reset();
        diagnostics::CommandDiagnostic diagnostic;
        std::string error;
        std::string resolution;
        auto parameters = stdexec::sync_wait(manager.getFirmwareParameters(
            eid, error, resolution, interfaces, true, validation, &diagnostic));
        ASSERT_TRUE(parameters.has_value());
        EXPECT_EQ(std::get<0>(*parameters),
                  PLDM_REQUESTER_MCTP_TRANSPORT_ERROR);
        EXPECT_TRUE(connection->loggingCalls.empty());
        EXPECT_FALSE(manager.reportRefreshCommandFailure(
            eid, std::get<0>(*parameters), diagnostic, error, resolution,
            interfaces, !isTarget && !validation));
        ASSERT_EQ(connection->loggingCalls.size(), 1U);
        EXPECT_EQ(connection->loggingCalls.front().additionalData.at(
                      "REDFISH_MESSAGE_ID"),
                  "NvidiaResourceEvent.1.0.DeviceDriverErrorsDetected");
        EXPECT_NE(connection->loggingCalls.front()
                      .additionalData.at("REDFISH_MESSAGE_ARGS")
                      .find("GetFirmwareParameters"),
                  std::string::npos);
        EXPECT_EQ(connection->loggingCalls.front().severity,
                  levelString(isTarget || validation
                                  ? LogLevel::Critical
                                  : LogLevel::Informational));
        EXPECT_FALSE(handler.hasTransportError(eid));
    }
}
#endif

#ifdef OEM_NVIDIA
namespace
{
void checkRefreshFailureReporting(InventoryManager& manager,
                                  pldm_firmware_update_commands command)
{
    constexpr mctp_eid_t eid = 48;
    AsyncDbusObjectServer loggingService("xyz.openbmc_project.Logging");
    auto statusIface = loggingService.server->add_interface(
        "/com/nvidia/state/device_status/48", "com.nvidia.State.DeviceState");
    statusIface->register_property(
        "DeviceStatus",
        makeStatusMap(
            DeviceState::DeviceHealth::Degraded,
            {{7,
              DeviceState::ErrorClass::MCTP,
              {{"REDFISH_MESSAGE_ID",
                "NvidiaResourceEvent.1.0.DeviceDriverErrorsDetected"},
               {"REDFISH_MESSAGE_ARGS",
                "MCTPControlMessage,Device48,I2C arbitration loss"}}}}));
    statusIface->initialize();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    auto& connection =
        utils::RecordingAsioConnectionProvider::getAsioConnection();
    dbus::MctpInterfaces interfaces;
    auto timeout =
        diagnostics::commandFailure(command, diagnostics::FailureStage::timeout,
                                    "Device48", PLDM_ERROR_NOT_READY);
    for (bool informational : {false, true})
    {
        SCOPED_TRACE(informational);
        connection->reset();
        // A specific MCTP cause replaces the otherwise redundant timeout.
        EXPECT_FALSE(manager.reportRefreshCommandFailure(
            eid, PLDM_ERROR_NOT_READY, timeout, "timeout", "retry", interfaces,
            informational));
        ASSERT_EQ(connection->loggingCalls.size(), 1U);
        EXPECT_EQ(connection->loggingCalls.front().additionalData.at(
                      "REDFISH_MESSAGE_ID"),
                  "NvidiaResourceEvent.1.0.DeviceDriverErrorsDetected");
        EXPECT_EQ(connection->loggingCalls.front().severity,
                  levelString(informational ? LogLevel::Informational
                                            : LogLevel::Critical));
        // Malformed PLDM data is reported directly, even with health errors.
        connection->reset();
        auto decode = diagnostics::commandFailure(
            command, diagnostics::FailureStage::decoding, "Device48",
            PLDM_ERROR_INVALID_LENGTH);
        EXPECT_TRUE(manager.reportRefreshCommandFailure(
            eid, PLDM_ERROR_INVALID_DATA, decode, "decode failed", "retry",
            interfaces, informational));
        ASSERT_EQ(connection->loggingCalls.size(), 1U);
        EXPECT_EQ(connection->loggingCalls.front().messageId,
                  "NvidiaUpdate.1.4.PLDMCommandDecodingFailed");
        EXPECT_EQ(connection->loggingCalls.front().severity,
                  levelString(informational ? LogLevel::Informational
                                            : LogLevel::Critical));
        // A healthy endpoint supplies no more-specific cause: log the timeout.
        statusIface->set_property(
            "DeviceStatus",
            makeStatusMap(DeviceState::DeviceHealth::Healthy, {}));
        connection->reset();
        EXPECT_TRUE(manager.reportRefreshCommandFailure(
            eid, PLDM_ERROR_NOT_READY, timeout, "timeout", "retry", interfaces,
            informational));
        ASSERT_EQ(connection->loggingCalls.size(), 1U);
        EXPECT_EQ(connection->loggingCalls.front().messageId,
                  "NvidiaUpdate.1.4.PLDMCommandResponseTimedOut");
        EXPECT_EQ(connection->loggingCalls.front().severity,
                  levelString(informational ? LogLevel::Informational
                                            : LogLevel::Critical));
        statusIface->set_property(
            "DeviceStatus",
            makeStatusMap(
                DeviceState::DeviceHealth::Degraded,
                {{7,
                  DeviceState::ErrorClass::MCTP,
                  {{"REDFISH_MESSAGE_ID",
                    "NvidiaResourceEvent.1.0.DeviceDriverErrorsDetected"},
                   {"REDFISH_MESSAGE_ARGS",
                    "MCTPControlMessage,Device48,I2C arbitration loss"}}}}));
    }
    // Preserve the old fallback if no command diagnostic was collected.
    statusIface->set_property(
        "DeviceStatus", makeStatusMap(DeviceState::DeviceHealth::Healthy, {}));
    connection->reset();
    EXPECT_TRUE(manager.reportRefreshCommandFailure(
        eid, PLDM_ERROR, {}, "discovery failed", "retry", interfaces, false));
    ASSERT_EQ(connection->loggingCalls.size(), 1U);
    EXPECT_EQ(connection->loggingCalls.front().additionalData.at(
                  "REDFISH_MESSAGE_ID"),
              resourceErrorsId);
    connection->reset();
}
} // namespace

TEST_F(InventoryManagerInternalTest, queryIdentifiersSelectsOneFailureReport)
{
    InventoryManager manager(nullptr, reqHandler, instanceIdDb, nullptr,
                             nullptr, nullptr, descriptorMap,
                             downstreamDescriptorMap, componentInfoMap,
                             downstreamComponentInfoMap);
    checkRefreshFailureReporting(manager, PLDM_QUERY_DEVICE_IDENTIFIERS);
}

TEST_F(InventoryManagerInternalTest, firmwareParametersSelectsOneFailureReport)
{
    InventoryManager manager(nullptr, reqHandler, instanceIdDb, nullptr,
                             nullptr, nullptr, descriptorMap,
                             downstreamDescriptorMap, componentInfoMap,
                             downstreamComponentInfoMap);
    checkRefreshFailureReporting(manager, PLDM_GET_FIRMWARE_PARAMETERS);
}
#endif
