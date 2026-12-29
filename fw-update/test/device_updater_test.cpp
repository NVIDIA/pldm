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
#include "libpldm/firmware_update.h"

#include "common/instance_id.hpp"
#include "common/utils.hpp"
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wkeyword-macro"
#endif
#define private public
#ifdef __clang__
#pragma clang diagnostic pop
#endif
#include "fw-update/device_updater.hpp"
#include "fw-update/error_handling.hpp"
#include "fw-update/package_parser.hpp"
#include "fw-update/update_manager.hpp"
#include "mocked_firmware_update_function.hpp"
#include "requester/handler.hpp"
#include "test/test_instance_id.hpp"

#include <libpldm/firmware_update.h>

#include <sdbusplus/bus.hpp>
#include <sdbusplus/test/sdbus_mock.hpp>
#include <sdeventplus/test/sdevent.hpp>
#include <xyz/openbmc_project/Software/ApplyTime/server.hpp>

#include <cerrno>
#include <cstring>
#include <fstream>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

using ::testing::_;
using namespace pldm;
using namespace pldm::fw_update;
using namespace std::chrono;

namespace
{
std::vector<uint8_t> readTestPackageFile(const char* path)
{
    std::ifstream ifs(path, std::ios::binary | std::ios::in | std::ios::ate);
    if (!ifs.good())
    {
        return {};
    }
    auto size = static_cast<size_t>(ifs.tellg());
    ifs.seekg(0, std::ios::beg);
    std::vector<uint8_t> data(size);
    ifs.read(reinterpret_cast<char*>(data.data()),
             static_cast<std::streamsize>(size));
    return data;
}
} // namespace

class DeviceUpdaterTest : public testing::Test
{
  protected:
    DeviceUpdaterTest() :
        packageBytes(readTestPackageFile("./test_pkg")),
        event(sdeventplus::Event::get_default()),
        reqHandler(nullptr, event, instanceIdDb, false, seconds(1), 2,
                   milliseconds(100)),
        updateManager(event, reqHandler, instanceIdDb, descriptorMap,
                      componentInfoMap, componentNameMap, true, nullptr),
        deviceUpdater(0, packageBytes.data(), packageBytes.size(),
                      fwDeviceIDRecord, compImageInfos, compInfo,
                      compIdNameInfo, 512, &updateManager)
    {
        fwDeviceIDRecord = {
            1,
            {0x00},
            "VersionString2",
            {{PLDM_FWUP_UUID,
              std::vector<uint8_t>{0x16, 0x20, 0x23, 0xC9, 0x3E, 0xC5, 0x41,
                                   0x15, 0x95, 0xF4, 0x48, 0x70, 0x1D, 0x49,
                                   0xD6, 0x75}}},
            {},
            {}};
        compImageInfos = {
            {10, 100, 0xFFFFFFFF, 0, 0, 139, 1024, "VersionString3"}};
        compInfo = {
            {std::make_pair(10, 100),
             std::make_tuple(1, "comp1Version", static_cast<uint16_t>(0))}};
        compIdNameInfo = {{11, "ComponentName1"},
                          {55555, "ComponentName2"},
                          {12, "ComponentName3"},
                          {66666, "ComponentName4"}};
    }

    void TearDown() override
    {
        drainPendingAsyncWork();
        finalizeAsyncHandle(deviceUpdater.deviceUpdaterHandle);
    }

    void runEvent(uint64_t timeoutUsec = 200000)
    {
        EXPECT_GE(sd_event_run(event.get(), timeoutUsec), 0);
    }

    bool requesterPending() const
    {
        if (!reqHandler.handlers.empty() ||
            !reqHandler.removeRequestContainer.empty())
        {
            return true;
        }

        for (const auto& [eid, queue] : reqHandler.endpointMessageQueues)
        {
            static_cast<void>(eid);
            if (queue->activeRequest || !queue->requestQueue.empty())
            {
                return true;
            }
        }

        return false;
    }

    void expireOutstandingRequests()
    {
        std::vector<requester::RequestKey> keys;
        keys.reserve(reqHandler.handlers.size());
        for (const auto& [key, value] : reqHandler.handlers)
        {
            static_cast<void>(value);
            if (!reqHandler.removeRequestContainer.contains(key))
            {
                keys.push_back(key);
            }
        }

        for (const auto& key : keys)
        {
            if (reqHandler.handlers.contains(key) &&
                !reqHandler.removeRequestContainer.contains(key))
            {
                reqHandler.instanceIdExpiryCallBack(key);
            }
        }
    }

    // Let the requests on a handler time out, as a silent FD would, until done.
    template <typename Done>
    void expireRequestsUntil(requester::Handler<requester::Request>& handler,
                             Done done)
    {
        for (int i = 0; i < 16 && !done(); ++i)
        {
            flushReadyEvents();
            std::vector<requester::RequestKey> pending;
            for (const auto& [key, value] : handler.handlers)
            {
                static_cast<void>(value);
                if (!handler.removeRequestContainer.contains(key))
                {
                    pending.push_back(key);
                }
            }
            for (const auto& key : pending)
            {
                handler.instanceIdExpiryCallBack(key);
            }
        }
    }

    void flushReadyEvents(int iterations = 8)
    {
        for (int i = 0; i < iterations; ++i)
        {
            runEvent(0);
        }
    }

    void drainPendingAsyncWork()
    {
        auto settleAsyncHandle = [](auto& handle) {
            if (!handle.has_value())
            {
                return false;
            }

            auto& [scope, rcOpt] = *handle;
            if (!rcOpt.has_value())
            {
                return true;
            }

            stdexec::sync_wait(scope.on_empty());
            handle.reset();
            return false;
        };

        for (int i = 0; i < 64; ++i)
        {
            flushReadyEvents();

            if (requesterPending())
            {
                expireOutstandingRequests();
            }

            const bool handlePending =
                settleAsyncHandle(deviceUpdater.deviceUpdaterHandle);

            flushReadyEvents();

            if (!requesterPending() && !handlePending &&
                !deviceUpdater.deviceUpdaterHandle.has_value())
            {
                flushReadyEvents();
                if (!requesterPending() &&
                    !deviceUpdater.deviceUpdaterHandle.has_value())
                {
                    return;
                }
            }
        }
    }

    template <typename Handle>
    void finalizeAsyncHandle(Handle& handle)
    {
        if (!handle.has_value())
        {
            return;
        }

        auto& [scope, rcOpt] = *handle;
        if (rcOpt.has_value())
        {
            stdexec::sync_wait(scope.on_empty());
        }

        handle.reset();
    }

    std::vector<uint8_t> packageBytes;
    mctp_eid_t eid{0};
    FirmwareDeviceIDRecord fwDeviceIDRecord;
    ComponentImageInfos compImageInfos;
    ComponentInfo compInfo;
    ComponentIdNameMap compIdNameInfo;
    sdeventplus::Event event;
    TestInstanceIdDb instanceIdDb;
    requester::Handler<requester::Request> reqHandler;
    DescriptorMap descriptorMap;
    ComponentInfoMap componentInfoMap;
    ComponentNameMap componentNameMap;
    UpdateManager updateManager;
    DeviceUpdater deviceUpdater;
};

TEST_F(DeviceUpdaterTest, refreshInventoryAfterActivationInvokesCallback)
{
    std::vector<std::pair<mctp_eid_t, bool>> calls;
    bool preUpdateValidationSeen = true;
    updateManager.refreshSingleEndpointCallback =
        [&calls, &preUpdateValidationSeen](
            mctp_eid_t e, bool isTarget,
            bool preUpdateValidation) -> exec::task<int> {
        calls.emplace_back(e, isTarget);
        preUpdateValidationSeen = preUpdateValidation;
        co_return PLDM_SUCCESS;
    };

    auto rc =
        stdexec::sync_wait(deviceUpdater.refreshInventoryAfterActivation());

    ASSERT_TRUE(rc.has_value());
    ASSERT_EQ(calls.size(), 1U);
    EXPECT_EQ(calls[0], std::make_pair(eid, true));
    EXPECT_FALSE(preUpdateValidationSeen);
}

TEST_F(DeviceUpdaterTest, refreshInventoryAfterActivationWithoutCallbackIsNoop)
{
    updateManager.refreshSingleEndpointCallback = nullptr;

    auto rc =
        stdexec::sync_wait(deviceUpdater.refreshInventoryAfterActivation());

    EXPECT_TRUE(rc.has_value());
}

TEST_F(DeviceUpdaterTest, refreshInventoryAfterActivationWithoutManagerIsNoop)
{
    DeviceUpdater orphan(eid, packageBytes.data(), packageBytes.size(),
                         fwDeviceIDRecord, compImageInfos, compInfo,
                         compIdNameInfo, 512, nullptr);

    auto rc = stdexec::sync_wait(orphan.refreshInventoryAfterActivation());

    EXPECT_TRUE(rc.has_value());
}

TEST_F(DeviceUpdaterTest, validatePackage)
{
    constexpr uintmax_t testPkgSize = 1163;
    uintmax_t packageSize = packageBytes.size();
    ASSERT_EQ(packageSize, testPkgSize);

    std::vector<uint8_t> packageHeader(testPkgSize);
    std::memcpy(packageHeader.data(), packageBytes.data(), testPkgSize);

    auto parser = parsePkgHeader(packageHeader.data(), packageHeader.size());
    EXPECT_NE(parser, nullptr);

    parser->parse(packageHeader, packageSize);
    const auto& fwDeviceIDRecords = parser->getFwDeviceIDRecords();
    const auto& testPkgCompImageInfos = parser->getComponentImageInfos();

    EXPECT_EQ(fwDeviceIDRecords.size(), 1);
    EXPECT_EQ(compImageInfos.size(), 1);
    EXPECT_EQ(fwDeviceIDRecords[0], fwDeviceIDRecord);
    EXPECT_EQ(testPkgCompImageInfos, compImageInfos);
}

TEST_F(DeviceUpdaterTest, requestUpdate)
{
    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) +
                                      sizeof(pldm_request_firmware_data_req)>
        reqFwDataReq{0x8A, 0x05, 0x15, 0x00, 0x00, 0x00,
                     0x00, 0x00, 0x02, 0x00, 0x00};

    auto requestMsg = reinterpret_cast<const pldm_msg*>(reqFwDataReq.data());
    uint8_t retryCount = 0;

    EXPECT_NO_THROW({
        auto co = deviceUpdater.processRequestUpdateResponse(
            eid, requestMsg, sizeof(struct pldm_request_update_resp),
            retryCount);
        stdexec::sync_wait(std::move(co));
    });
}

TEST_F(DeviceUpdaterTest, processRequestDownstreamDeviceUpdateResponseShort)
{
    // DSP0267 12.17: GetPackageDataMaximumTransferSize is only present when
    // DDWillSendGetPackageDataCommand is 2, so a 4-byte response is valid.
    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) + 4> resp{
        0x0A, 0x05, 0x20, 0x00, 0x00, 0x00, 0x00};

    auto responseMsg = reinterpret_cast<const pldm_msg*>(resp.data());
    uint8_t retryCount = 0;

    EXPECT_NO_THROW({
        auto co = deviceUpdater.processRequestDownstreamDeviceUpdateResponse(
            eid, responseMsg, 4, retryCount);
        auto rc = stdexec::sync_wait(std::move(co));
        ASSERT_TRUE(rc.has_value());
        EXPECT_EQ(std::get<0>(rc.value()), PLDM_SUCCESS);
    });
}

TEST_F(
    DeviceUpdaterTest,
    processRequestDownstreamDeviceUpdateResponseErrorLeavesCompletionToCaller)
{
    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) + 4> resp{
        0x0A, 0x05, 0x20, PLDM_ERROR, 0x00, 0x00, 0x00};

    auto responseMsg = reinterpret_cast<const pldm_msg*>(resp.data());

    auto rc = stdexec::sync_wait(
        deviceUpdater.processRequestDownstreamDeviceUpdateResponse(
            eid, responseMsg, 4, 0));

    ASSERT_TRUE(rc.has_value());
    EXPECT_EQ(std::get<0>(rc.value()), PLDM_ERROR);
    EXPECT_TRUE(updateManager.deviceUpdateCompletionMap.empty());
}

TEST_F(
    DeviceUpdaterTest,
    processRequestDownstreamDeviceUpdateResponseDecodeFailureLeavesCompletionToCaller)
{
    // The response claims no payload. libpldm looks at the completion code
    // byte before it checks the length, so the buffer holds that byte: a
    // header-only buffer would have it read past the array.
    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) + 1> resp{
        0x0A, 0x05, 0x20, PLDM_SUCCESS};

    auto responseMsg = reinterpret_cast<const pldm_msg*>(resp.data());

    auto rc = stdexec::sync_wait(
        deviceUpdater.processRequestDownstreamDeviceUpdateResponse(
            eid, responseMsg, 0, maxDecodeFailureRetries));

    ASSERT_TRUE(rc.has_value());
    EXPECT_EQ(std::get<0>(rc.value()), PLDM_ERROR_INVALID_DATA);
    EXPECT_TRUE(updateManager.deviceUpdateCompletionMap.empty());
}

TEST_F(DeviceUpdaterTest,
       private_method_sendPassCompTableRequest_PLDM_START_AND_END)
{
    size_t offset = 0;

    EXPECT_NO_THROW({
        auto co = deviceUpdater.sendPassCompTableRequest(offset);
        auto rc = stdexec::sync_wait(std::move(co));
        ASSERT_TRUE(rc.has_value());
    });
}

TEST_F(DeviceUpdaterTest, private_method_sendPassCompTableRequest_PLDM_START)
{
    size_t offset = 0;

    FirmwareDeviceIDRecord fwDeviceIDRecord2;
    fwDeviceIDRecord2 = {
        1,
        {0x00, 0x01, 0x02},
        "VersionString2",
        {{PLDM_FWUP_UUID,
          std::vector<uint8_t>{0x16, 0x20, 0x23, 0xC9, 0x3E, 0xC5, 0x41, 0x15,
                               0x95, 0xF4, 0x48, 0x70, 0x1D, 0x49, 0xD6,
                               0x75}}},
        {},
        {}};

    EXPECT_NO_THROW({
        auto co = deviceUpdater.sendPassCompTableRequest(offset);
        auto rc = stdexec::sync_wait(std::move(co));
        ASSERT_TRUE(rc.has_value());
    });
}

TEST_F(DeviceUpdaterTest, passCompTable)
{
    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) +
                                      sizeof(pldm_request_firmware_data_req)>
        reqFwDataReq{0x8A, 0x05, 0x15, 0x00, 0x00, 0x00,
                     0x00, 0x00, 0x02, 0x00, 0x00};

    auto requestMsg = reinterpret_cast<const pldm_msg*>(reqFwDataReq.data());
    uint8_t retryCount = 0;

    EXPECT_NO_THROW({
        auto co = deviceUpdater.processPassCompTableResponse(
            eid, requestMsg, sizeof(struct pldm_pass_component_table_resp),
            retryCount, 0);
        auto rc = stdexec::sync_wait(std::move(co));
        ASSERT_TRUE(rc.has_value());
    });
}

TEST_F(DeviceUpdaterTest, sendActivateFirmwareRequest)
{
    EXPECT_NO_THROW({
        [[maybe_unused]] auto co = deviceUpdater.sendActivateFirmwareRequest();
    });
}

TEST_F(DeviceUpdaterTest, activateFirmware)
{
    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) +
                                      sizeof(pldm_activate_firmware_resp)>
        activateFirmwareReq{0x8A, 0x05, 0x15, 0x00, 0x00, 0x00};

    auto requestMsg =
        reinterpret_cast<const pldm_msg*>(activateFirmwareReq.data());
    uint8_t retryCount = 0;

    EXPECT_NO_THROW({
        auto co = deviceUpdater.processActivateFirmwareResponse(
            eid, requestMsg, sizeof(struct pldm_activate_firmware_resp),
            retryCount);
        auto rc = stdexec::sync_wait(std::move(co));
        ASSERT_TRUE(rc.has_value());
    });
}

TEST_F(DeviceUpdaterTest, sendCommandNotExpectedResponse)
{
    const pldm_msg pldmmsg{};

    EXPECT_NO_THROW({ sendCommandNotExpectedResponse(&pldmmsg, 0); });
}

TEST_F(DeviceUpdaterTest, requestFwDataRejectedAfterTimeoutCancellation)
{
    const pldm_msg pldmmsg{};
    deviceUpdater.timeoutCancellationRequested = true;

    auto response = deviceUpdater.requestFwData(&pldmmsg, 0);

    ASSERT_GE(response.size(), sizeof(pldm_msg));
    auto responseMsg = reinterpret_cast<const pldm_msg*>(response.data());
    EXPECT_EQ(responseMsg->payload[0], PLDM_FWUP_COMMAND_NOT_EXPECTED);
}

TEST_F(DeviceUpdaterTest,
       handleUpdateTimeoutStopsComponentTimersAndDeferredWork)
{
    constexpr size_t componentOffset = 0;
    auto compUpdater = std::make_unique<ComponentUpdater>(
        eid, packageBytes.data(), packageBytes.size(), fwDeviceIDRecord,
        compImageInfos, compInfo, compIdNameInfo, 512, &updateManager,
        &deviceUpdater, componentOffset);
    compUpdater->createRequestFwDataTimer();
    compUpdater->createCompleteCommandsTimeoutTimer();
    compUpdater->pendingPostResponseAction = [] {};
    compUpdater->pldmRequest = std::make_unique<sdeventplus::source::Defer>(
        updateManager.event, [](EventBase&) {});

    auto* compUpdaterPtr = compUpdater.get();
    deviceUpdater.componentUpdaterMap.emplace(
        componentOffset, std::make_pair(std::move(compUpdater), false));

    std::get<ApplicableComponents>(fwDeviceIDRecord).clear();
    deviceUpdater.handleUpdateTimeout();

    EXPECT_TRUE(deviceUpdater.timeoutCancellationRequested);
    EXPECT_EQ(compUpdaterPtr->reqFwDataTimer, nullptr);
    EXPECT_EQ(compUpdaterPtr->completeCommandsTimeoutTimer, nullptr);
    EXPECT_EQ(compUpdaterPtr->pldmRequest, nullptr);
    EXPECT_FALSE(static_cast<bool>(compUpdaterPtr->pendingPostResponseAction));
}

TEST(DeviceUpdaterSequence, command_RequestUpdate)
{
    struct DeviceUpdaterState deviceUpdaterState;

    DeviceUpdaterSequence sequence = deviceUpdaterState.nextState(
        DeviceUpdaterSequence::RequestUpdate, 0, 0);

    EXPECT_EQ(sequence, DeviceUpdaterSequence::PassComponentTable);
}

TEST(DeviceUpdaterSequence, command_PassComponentTable)
{
    struct DeviceUpdaterState deviceUpdaterState;

    DeviceUpdaterSequence sequence = deviceUpdaterState.nextState(
        DeviceUpdaterSequence::PassComponentTable, 0, 0);

    EXPECT_EQ(sequence, DeviceUpdaterSequence::ActivateFirmware);
}

TEST(DeviceUpdaterSequence,
     command_PassComponentTable_compIndex_less_then_numComps)
{
    struct DeviceUpdaterState deviceUpdaterState;

    DeviceUpdaterSequence sequence = deviceUpdaterState.nextState(
        DeviceUpdaterSequence::PassComponentTable, 0, 1);

    EXPECT_EQ(sequence, DeviceUpdaterSequence::PassComponentTable);
}

TEST(DeviceUpdaterSequence, command_Invalid)
{
    struct DeviceUpdaterState deviceUpdaterState;

    DeviceUpdaterSequence sequence =
        deviceUpdaterState.nextState(DeviceUpdaterSequence::Invalid, 0, 0);

    EXPECT_EQ(sequence, DeviceUpdaterSequence::Invalid);
}

TEST(DeviceUpdaterSequence, command_Invalid_state)
{
    struct DeviceUpdaterState deviceUpdaterState;

    DeviceUpdaterSequence sequence =
        deviceUpdaterState.nextState(DeviceUpdaterSequence::Invalid, 0, 0);

    EXPECT_EQ(sequence, DeviceUpdaterSequence::Invalid);
}

TEST(DeviceUpdaterSequence, command_ActivateFirmware)
{
    struct DeviceUpdaterState deviceUpdaterState;

    DeviceUpdaterSequence sequence = deviceUpdaterState.nextState(
        DeviceUpdaterSequence::ActivateFirmware, 0, 0);

    EXPECT_EQ(sequence, DeviceUpdaterSequence::Invalid);
}

TEST(DeviceUpdaterSequence, command_RetryRequest)
{
    struct DeviceUpdaterState deviceUpdaterState;

    DeviceUpdaterSequence sequence =
        deviceUpdaterState.nextState(DeviceUpdaterSequence::Valid, 0, 0);

    EXPECT_EQ(sequence, DeviceUpdaterSequence::RetryRequest);
}

TEST_F(DeviceUpdaterTest, sendcancelUpdateRequest)
{
    EXPECT_NO_THROW({
        [[maybe_unused]] auto co = deviceUpdater.sendCancelUpdateRequest();
    });
}

TEST_F(DeviceUpdaterTest, cancelUpdate_empty_response)
{
    EXPECT_NO_THROW({
        [[maybe_unused]] auto co =
            deviceUpdater.processCancelUpdateResponse(eid, nullptr, 0);
    });
}

TEST_F(DeviceUpdaterTest, cancelUpdate)
{
    const pldm_msg pldmmsg{};

    EXPECT_NO_THROW({
        [[maybe_unused]] auto co =
            deviceUpdater.processCancelUpdateResponse(eid, &pldmmsg, 0);
    });
}

TEST_F(DeviceUpdaterTest, sendRequestUpdate)
{
    EXPECT_NO_THROW({
        [[maybe_unused]] auto co = deviceUpdater.sendRequestUpdate();
    });
}

TEST_F(DeviceUpdaterTest, updateComponentCompletion)
{
    size_t componentOffset = 0;
    std::unique_ptr<ComponentUpdater> compUpdater =
        std::make_unique<ComponentUpdater>(
            eid, packageBytes.data(), packageBytes.size(), fwDeviceIDRecord,
            compImageInfos, compInfo, compIdNameInfo, 512, &updateManager,
            &deviceUpdater, componentOffset);
    deviceUpdater.componentUpdaterMap.emplace(
        componentOffset, std::make_pair(std::move(compUpdater), false));
    EXPECT_NO_THROW({
        [[maybe_unused]] auto co = deviceUpdater.updateComponentCompletion(
            0, ComponentUpdateStatus::UpdateFailed);
    });
}

TEST_F(DeviceUpdaterTest, requestFwDataWithoutComponentUpdaterMap)
{
    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) +
                                      sizeof(pldm_request_firmware_data_req)>
        reqFwDataReq{0x8A, 0x05, 0x15, 0x00, 0x00, 0x00,
                     0x00, 0x00, 0x02, 0x00, 0x00};
    auto requestMsg = reinterpret_cast<const pldm_msg*>(reqFwDataReq.data());

    auto response = deviceUpdater.requestFwData(
        requestMsg, sizeof(pldm_request_firmware_data_req));
    ASSERT_GE(response.size(), sizeof(pldm_msg_hdr) + 1);
    EXPECT_EQ(response[sizeof(pldm_msg_hdr)], PLDM_FWUP_COMMAND_NOT_EXPECTED);
}

TEST_F(DeviceUpdaterTest, transferCompleteWithoutComponentUpdaterMap)
{
    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) + sizeof(uint8_t)>
        transferCompleteReq{0x8A, 0x05, 0x16, 0x00};
    auto requestMsg =
        reinterpret_cast<const pldm_msg*>(transferCompleteReq.data());

    auto response = deviceUpdater.transferComplete(requestMsg, sizeof(uint8_t));
    ASSERT_GE(response.size(), sizeof(pldm_msg_hdr) + 1);
    EXPECT_EQ(response[sizeof(pldm_msg_hdr)], PLDM_FWUP_COMMAND_NOT_EXPECTED);
}

TEST_F(DeviceUpdaterTest, verifyCompleteWithoutComponentUpdaterMap)
{
    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) + sizeof(uint8_t)>
        verifyCompleteReq{0x8A, 0x05, 0x17, 0x00};
    auto requestMsg =
        reinterpret_cast<const pldm_msg*>(verifyCompleteReq.data());

    auto response = deviceUpdater.verifyComplete(requestMsg, sizeof(uint8_t));
    ASSERT_GE(response.size(), sizeof(pldm_msg_hdr) + 1);
    EXPECT_EQ(response[sizeof(pldm_msg_hdr)], PLDM_FWUP_COMMAND_NOT_EXPECTED);
}

TEST_F(DeviceUpdaterTest, applyCompleteWithoutComponentUpdaterMap)
{
    constexpr std::array<uint8_t,
                         sizeof(pldm_msg_hdr) + sizeof(pldm_apply_complete_req)>
        applyCompleteReq{0x00, 0x00, 0x18, 0x00, 0x00, 0x00};
    auto requestMsg =
        reinterpret_cast<const pldm_msg*>(applyCompleteReq.data());

    auto response = deviceUpdater.applyComplete(
        requestMsg, sizeof(pldm_apply_complete_req));
    ASSERT_GE(response.size(), sizeof(pldm_msg_hdr) + 1);
    EXPECT_EQ(response[sizeof(pldm_msg_hdr)], PLDM_FWUP_COMMAND_NOT_EXPECTED);
}

TEST_F(DeviceUpdaterTest, requestFwDataWithComponentUpdaterMapRoutesToComponent)
{
    size_t componentOffset = 0;
    std::unique_ptr<ComponentUpdater> compUpdater =
        std::make_unique<ComponentUpdater>(
            eid, packageBytes.data(), packageBytes.size(), fwDeviceIDRecord,
            compImageInfos, compInfo, compIdNameInfo, 512, &updateManager,
            &deviceUpdater, componentOffset);
    compUpdater->createRequestFwDataTimer();
    compUpdater->componentUpdaterState.set(
        ComponentUpdaterSequence::RequestFirmwareData);
    deviceUpdater.componentUpdaterMap.emplace(
        componentOffset, std::make_pair(std::move(compUpdater), false));

    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) +
                                      sizeof(pldm_request_firmware_data_req)>
        reqFwDataReq{0x8A, 0x05, 0x15, 0x00, 0x00, 0x00,
                     0x00, 0x00, 0x02, 0x00, 0x00};
    auto requestMsg = reinterpret_cast<const pldm_msg*>(reqFwDataReq.data());

    auto response = deviceUpdater.requestFwData(
        requestMsg, sizeof(pldm_request_firmware_data_req));
    ASSERT_GE(response.size(), sizeof(pldm_msg_hdr) + 1);
    EXPECT_EQ(response[sizeof(pldm_msg_hdr)], PLDM_SUCCESS);
}

TEST_F(DeviceUpdaterTest,
       transferCompleteWithComponentUpdaterMapRoutesToComponent)
{
    size_t componentOffset = 0;
    std::unique_ptr<ComponentUpdater> compUpdater =
        std::make_unique<ComponentUpdater>(
            eid, packageBytes.data(), packageBytes.size(), fwDeviceIDRecord,
            compImageInfos, compInfo, compIdNameInfo, 512, &updateManager,
            &deviceUpdater, componentOffset);
    compUpdater->componentUpdaterState.prev =
        ComponentUpdaterSequence::TransferComplete;
    compUpdater->componentUpdaterState.current =
        ComponentUpdaterSequence::Invalid;
    deviceUpdater.componentUpdaterMap.emplace(
        componentOffset, std::make_pair(std::move(compUpdater), false));

    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) + sizeof(uint8_t)>
        transferCompleteReq{0x8A, 0x05, 0x16, 0x00};
    auto requestMsg =
        reinterpret_cast<const pldm_msg*>(transferCompleteReq.data());

    auto response = deviceUpdater.transferComplete(requestMsg, sizeof(uint8_t));
    ASSERT_GE(response.size(), sizeof(pldm_msg_hdr) + 1);
    EXPECT_EQ(response[sizeof(pldm_msg_hdr)], PLDM_SUCCESS);
}

TEST_F(DeviceUpdaterTest,
       verifyCompleteWithComponentUpdaterMapRoutesToComponent)
{
    size_t componentOffset = 0;
    std::unique_ptr<ComponentUpdater> compUpdater =
        std::make_unique<ComponentUpdater>(
            eid, packageBytes.data(), packageBytes.size(), fwDeviceIDRecord,
            compImageInfos, compInfo, compIdNameInfo, 512, &updateManager,
            &deviceUpdater, componentOffset);
    compUpdater->componentUpdaterState.prev =
        ComponentUpdaterSequence::VerifyComplete;
    compUpdater->componentUpdaterState.current =
        ComponentUpdaterSequence::Invalid;
    deviceUpdater.componentUpdaterMap.emplace(
        componentOffset, std::make_pair(std::move(compUpdater), false));

    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) + sizeof(uint8_t)>
        verifyCompleteReq{0x8A, 0x05, 0x17, 0x00};
    auto requestMsg =
        reinterpret_cast<const pldm_msg*>(verifyCompleteReq.data());

    auto response = deviceUpdater.verifyComplete(requestMsg, sizeof(uint8_t));
    ASSERT_GE(response.size(), sizeof(pldm_msg_hdr) + 1);
    EXPECT_EQ(response[sizeof(pldm_msg_hdr)], PLDM_SUCCESS);
}

TEST_F(DeviceUpdaterTest, applyCompleteWithComponentUpdaterMapRoutesToComponent)
{
    size_t componentOffset = 0;
    std::unique_ptr<ComponentUpdater> compUpdater =
        std::make_unique<ComponentUpdater>(
            eid, packageBytes.data(), packageBytes.size(), fwDeviceIDRecord,
            compImageInfos, compInfo, compIdNameInfo, 512, &updateManager,
            &deviceUpdater, componentOffset);
    compUpdater->componentUpdaterState.prev =
        ComponentUpdaterSequence::ApplyComplete;
    compUpdater->componentUpdaterState.current =
        ComponentUpdaterSequence::Invalid;
    deviceUpdater.componentUpdaterMap.emplace(
        componentOffset, std::make_pair(std::move(compUpdater), false));

    constexpr std::array<uint8_t,
                         sizeof(pldm_msg_hdr) + sizeof(pldm_apply_complete_req)>
        applyCompleteReq{0x00, 0x00, 0x18, 0x00, 0x00, 0x00};
    auto requestMsg =
        reinterpret_cast<const pldm_msg*>(applyCompleteReq.data());

    auto response = deviceUpdater.applyComplete(
        requestMsg, sizeof(pldm_apply_complete_req));
    ASSERT_GE(response.size(), sizeof(pldm_msg_hdr) + 1);
    EXPECT_EQ(response[sizeof(pldm_msg_hdr)], PLDM_SUCCESS);
}

TEST_F(DeviceUpdaterTest, deviceUpdaterHandlerReturnsWhenUpdateAlreadyPending)
{
    deviceUpdater.deviceUpdaterHandle.emplace();
    EXPECT_NO_THROW({ deviceUpdater.deviceUpdaterHandler(); });
}

TEST_F(DeviceUpdaterTest, deviceUpdaterHandlerStartsWhenNoExistingHandle)
{
    EXPECT_FALSE(deviceUpdater.deviceUpdaterHandle.has_value());

    EXPECT_NO_THROW({ deviceUpdater.deviceUpdaterHandler(); });
    EXPECT_TRUE(deviceUpdater.deviceUpdaterHandle.has_value());
}

TEST_F(DeviceUpdaterTest, deviceUpdaterHandlerResetsCompletedHandle)
{
    auto& [scope, rcOpt] = deviceUpdater.deviceUpdaterHandle.emplace();
    (void)scope;
    rcOpt.emplace(PLDM_SUCCESS);

    EXPECT_NO_THROW({ deviceUpdater.deviceUpdaterHandler(); });
    EXPECT_TRUE(deviceUpdater.deviceUpdaterHandle.has_value());
}

TEST_F(DeviceUpdaterTest, onResponseSendCompleteWithoutTrackedComponentIsNoop)
{
    EXPECT_NO_THROW({ deviceUpdater.onResponseSendComplete(true); });
}

TEST_F(DeviceUpdaterTest, onResponseSendCompleteWithTrackedComponentIsNoop)
{
    size_t componentOffset = 0;
    std::unique_ptr<ComponentUpdater> compUpdater =
        std::make_unique<ComponentUpdater>(
            eid, packageBytes.data(), packageBytes.size(), fwDeviceIDRecord,
            compImageInfos, compInfo, compIdNameInfo, 512, &updateManager,
            &deviceUpdater, componentOffset);
    deviceUpdater.componentUpdaterMap.emplace(
        componentOffset, std::make_pair(std::move(compUpdater), false));

    EXPECT_NO_THROW({ deviceUpdater.onResponseSendComplete(true); });
}

TEST_F(DeviceUpdaterTest, isComponentFailedReturnsFalseWhenMissing)
{
    EXPECT_FALSE(deviceUpdater.isComponentFailed(0));
}

TEST_F(DeviceUpdaterTest, isComponentFailedReturnsFalseWhenComponentSucceeded)
{
    size_t componentOffset = 0;
    std::unique_ptr<ComponentUpdater> compUpdater =
        std::make_unique<ComponentUpdater>(
            eid, packageBytes.data(), packageBytes.size(), fwDeviceIDRecord,
            compImageInfos, compInfo, compIdNameInfo, 512, &updateManager,
            &deviceUpdater, componentOffset);
    deviceUpdater.componentUpdaterMap.emplace(
        componentOffset, std::make_pair(std::move(compUpdater), true));

    EXPECT_FALSE(deviceUpdater.isComponentFailed(componentOffset));
}

TEST_F(DeviceUpdaterTest, isComponentFailedReturnsTrueWhenComponentFailed)
{
    size_t componentOffset = 0;
    std::unique_ptr<ComponentUpdater> compUpdater =
        std::make_unique<ComponentUpdater>(
            eid, packageBytes.data(), packageBytes.size(), fwDeviceIDRecord,
            compImageInfos, compInfo, compIdNameInfo, 512, &updateManager,
            &deviceUpdater, componentOffset);
    deviceUpdater.componentUpdaterMap.emplace(
        componentOffset, std::make_pair(std::move(compUpdater), false));

    EXPECT_TRUE(deviceUpdater.isComponentFailed(componentOffset));
}

TEST_F(DeviceUpdaterTest,
       isLiveActivationSupportedReturnsFalseWhenCompInfoEmpty)
{
    ComponentInfo emptyCompInfo{};
    DeviceUpdater localUpdater(eid, packageBytes.data(), packageBytes.size(),
                               fwDeviceIDRecord, compImageInfos, emptyCompInfo,
                               compIdNameInfo, 512, &updateManager);
    EXPECT_FALSE(localUpdater.isLiveActivationSupported());
}

TEST_F(DeviceUpdaterTest,
       isLiveActivationSupportedReturnsFalseWhenComponentMissingInCompInfo)
{
    ComponentInfo mismatchedCompInfo{};
    mismatchedCompInfo[{20, 200}] = std::make_tuple(
        static_cast<uint8_t>(1), std::string("v"),
        static_cast<uint16_t>(1 << PLDM_ACTIVATION_SELF_CONTAINED));
    DeviceUpdater localUpdater(
        eid, packageBytes.data(), packageBytes.size(), fwDeviceIDRecord,
        compImageInfos, mismatchedCompInfo, compIdNameInfo, 512,
        &updateManager);
    localUpdater.componentActivationModifications.value =
        (1 << PLDM_ACTIVATION_SELF_CONTAINED);

    EXPECT_FALSE(localUpdater.isLiveActivationSupported());
}

TEST_F(DeviceUpdaterTest,
       isLiveActivationSupportedReturnsFalseWhenSelfContainedNotSupported)
{
    ComponentInfo nonSelfContainedCompInfo{};
    nonSelfContainedCompInfo[{10, 100}] = std::make_tuple(
        static_cast<uint8_t>(1), std::string("v"), static_cast<uint16_t>(0));
    DeviceUpdater localUpdater(
        eid, packageBytes.data(), packageBytes.size(), fwDeviceIDRecord,
        compImageInfos, nonSelfContainedCompInfo, compIdNameInfo, 512,
        &updateManager);
    localUpdater.componentActivationModifications.value =
        (1 << PLDM_ACTIVATION_SELF_CONTAINED);

    EXPECT_FALSE(localUpdater.isLiveActivationSupported());
}

TEST_F(DeviceUpdaterTest, isLiveActivationSupportedReturnsTrueForImmediate)
{
    using ApplyTimes = sdbusplus::xyz::openbmc_project::Software::server::
        ApplyTime::RequestedApplyTimes;

    updateManager.setRequestedApplyTime(ApplyTimes::Immediate);
    ComponentInfo selfContainedCompInfo{};
    selfContainedCompInfo[{10, 100}] = std::make_tuple(
        static_cast<uint8_t>(1), std::string("v"),
        static_cast<uint16_t>(1 << PLDM_ACTIVATION_SELF_CONTAINED));
    ComponentImageInfos localCompImageInfos = compImageInfos;
    DeviceUpdater localUpdater(
        eid, packageBytes.data(), packageBytes.size(), fwDeviceIDRecord,
        localCompImageInfos, selfContainedCompInfo, compIdNameInfo, 512,
        &updateManager);
    localUpdater.componentActivationModifications.value =
        (1 << PLDM_ACTIVATION_SELF_CONTAINED);

    EXPECT_TRUE(localUpdater.isLiveActivationSupported());
}

TEST_F(DeviceUpdaterTest,
       isLiveActivationSupportedReturnsTrueWhenPackageRequestsSelfContained)
{
    using ApplyTimes = sdbusplus::xyz::openbmc_project::Software::server::
        ApplyTime::RequestedApplyTimes;

    updateManager.setRequestedApplyTime(ApplyTimes::OnReset);
    ComponentInfo selfContainedCompInfo{};
    selfContainedCompInfo[{10, 100}] = std::make_tuple(
        static_cast<uint8_t>(1), std::string("v"),
        static_cast<uint16_t>(1 << PLDM_ACTIVATION_SELF_CONTAINED));
    ComponentImageInfos localCompImageInfos = compImageInfos;
    std::get<static_cast<size_t>(
        ComponentImageInfoPos::ReqCompActivationMethodPos)>(
        localCompImageInfos[0])
        .set(PLDM_ACTIVATION_SELF_CONTAINED);

    DeviceUpdater localUpdater(
        eid, packageBytes.data(), packageBytes.size(), fwDeviceIDRecord,
        localCompImageInfos, selfContainedCompInfo, compIdNameInfo, 512,
        &updateManager);
    localUpdater.componentActivationModifications.value =
        (1 << PLDM_ACTIVATION_SELF_CONTAINED);

    EXPECT_TRUE(localUpdater.isLiveActivationSupported());
}

TEST_F(
    DeviceUpdaterTest,
    isLiveActivationSupportedReturnsTrueWhenActivationModUnsetButDeviceAndPackageAgree)
{
    // ComponentActivationMethodsModifications is only populated by the FD
    // when ApplyComplete reports
    // PLDM_FWUP_APPLY_SUCCESS_WITH_ACTIVATION_METHOD (DSP0267 Table 26) --
    // an explicit runtime change from what GetFirmwareParameters originally
    // advertised. The common case (plain PLDM_FWUP_APPLY_SUCCESS) leaves it
    // unset, and that must not veto self-contained activation when the
    // device already advertised self-contained support and the package
    // requests it.
    using ApplyTimes = sdbusplus::xyz::openbmc_project::Software::server::
        ApplyTime::RequestedApplyTimes;

    updateManager.setRequestedApplyTime(ApplyTimes::Immediate);
    ComponentInfo selfContainedCompInfo{};
    selfContainedCompInfo[{10, 100}] = std::make_tuple(
        static_cast<uint8_t>(1), std::string("v"),
        static_cast<uint16_t>(1 << PLDM_ACTIVATION_SELF_CONTAINED));
    ComponentImageInfos localCompImageInfos = compImageInfos;
    std::get<static_cast<size_t>(
        ComponentImageInfoPos::ReqCompActivationMethodPos)>(
        localCompImageInfos[0])
        .set(PLDM_ACTIVATION_SELF_CONTAINED);

    DeviceUpdater localUpdater(
        eid, packageBytes.data(), packageBytes.size(), fwDeviceIDRecord,
        localCompImageInfos, selfContainedCompInfo, compIdNameInfo, 512,
        &updateManager);
    localUpdater.componentActivationModifications.value = 0;

    EXPECT_TRUE(localUpdater.isLiveActivationSupported());
}

TEST_F(
    DeviceUpdaterTest,
    isLiveActivationSupportedReturnsFalseWhenActivationModExplicitlyExcludesSelfContained)
{
    // When the FD *does* report an explicit activation-method modification
    // (nonzero) that does not include self-contained, that explicit signal
    // vetoes the self-contained activation a package requests. Under the
    // Immediate apply time, which asks for ISSU, it does not: the
    // self-contained request still goes out.
    using ApplyTimes = sdbusplus::xyz::openbmc_project::Software::server::
        ApplyTime::RequestedApplyTimes;

    updateManager.setRequestedApplyTime(ApplyTimes::OnReset);
    ComponentInfo selfContainedCompInfo{};
    selfContainedCompInfo[{10, 100}] = std::make_tuple(
        static_cast<uint8_t>(1), std::string("v"),
        static_cast<uint16_t>(1 << PLDM_ACTIVATION_SELF_CONTAINED));
    ComponentImageInfos localCompImageInfos = compImageInfos;
    std::get<static_cast<size_t>(
        ComponentImageInfoPos::ReqCompActivationMethodPos)>(
        localCompImageInfos[0])
        .set(PLDM_ACTIVATION_SELF_CONTAINED);

    DeviceUpdater localUpdater(
        eid, packageBytes.data(), packageBytes.size(), fwDeviceIDRecord,
        localCompImageInfos, selfContainedCompInfo, compIdNameInfo, 512,
        &updateManager);
    localUpdater.componentActivationModifications.value =
        (1 << PLDM_ACTIVATION_AUTOMATIC);

    EXPECT_TRUE(localUpdater.applyCompleteExcludesSelfContained());
    EXPECT_FALSE(localUpdater.isLiveActivationSupported());

    updateManager.setRequestedApplyTime(ApplyTimes::Immediate);
    EXPECT_TRUE(localUpdater.isLiveActivationSupported());

    // A modification that keeps the method excludes nothing
    localUpdater.componentActivationModifications.value =
        (1 << PLDM_ACTIVATION_AUTOMATIC) |
        (1 << PLDM_ACTIVATION_SELF_CONTAINED);
    EXPECT_FALSE(localUpdater.applyCompleteExcludesSelfContained());
}

TEST_F(
    DeviceUpdaterTest,
    isLiveActivationSupportedReturnsTrueForDownstreamDeviceSupportingOnlySelfContained)
{
    // A downstream device that advertises ComponentActivationMethods == only
    // bit[1] (Self-Contained, e.g. 0x2, no Automatic/reset/reboot/power-cycle
    // bits at all) has no other way to complete an update. If the package
    // also requests self-contained activation for that component, the UA
    // must request it -- this is the exact scenario observed against a
    // transceiver rig (nvbug 6727528 follow-up): ActivateFirmware was
    // sent with SelfContainedActivationRequest=0 despite the device
    // advertising ActivationMethods=0x2 and the package's
    // RequestedComponentActivationMethod requesting self-contained.
    using ApplyTimes = sdbusplus::xyz::openbmc_project::Software::server::
        ApplyTime::RequestedApplyTimes;

    updateManager.setRequestedApplyTime(ApplyTimes::OnReset);

    ComponentImageInfos localCompImageInfos = compImageInfos;
    std::get<static_cast<size_t>(
        ComponentImageInfoPos::ReqCompActivationMethodPos)>(
        localCompImageInfos[0])
        .set(PLDM_ACTIVATION_SELF_CONTAINED);

    DownstreamComponentInfo downstreamComponentInfo{
        {0, std::make_tuple(
                std::string("v"),
                static_cast<uint16_t>(1 << PLDM_ACTIVATION_SELF_CONTAINED))}};
    DownstreamUpdateJob job{0, DownstreamUpdateAddressMode::SingleDevice, {0}};

    ComponentInfo emptyCompInfo{};
    DeviceUpdater localUpdater(
        eid, packageBytes.data(), packageBytes.size(), fwDeviceIDRecord,
        localCompImageInfos, emptyCompInfo, compIdNameInfo, 512, &updateManager,
        job, &downstreamComponentInfo);
    localUpdater.componentActivationModifications.value = 0;

    EXPECT_TRUE(localUpdater.isLiveActivationSupported());
}

TEST_F(DeviceUpdaterTest, downstreamJobKeepsComponentInfoAfterEndpointRemoval)
{
    using ApplyTimes = sdbusplus::xyz::openbmc_project::Software::server::
        ApplyTime::RequestedApplyTimes;

    updateManager.setRequestedApplyTime(ApplyTimes::OnReset);
    ComponentImageInfos localCompImageInfos = compImageInfos;
    std::get<static_cast<size_t>(
        ComponentImageInfoPos::ReqCompActivationMethodPos)>(
        localCompImageInfos[0])
        .set(PLDM_ACTIVATION_SELF_CONTAINED);

    // The inventory manager owns this map and changes it on its own schedule.
    DownstreamComponentInfoMap discovered;
    discovered[eid] = {
        {0, std::make_tuple(
                std::string("v"),
                static_cast<uint16_t>(1 << PLDM_ACTIVATION_SELF_CONTAINED))}};
    DownstreamUpdateJob job{0, DownstreamUpdateAddressMode::SingleDevice, {0}};
    ComponentInfo emptyCompInfo{};
    DeviceUpdater localUpdater(
        eid, packageBytes.data(), packageBytes.size(), fwDeviceIDRecord,
        localCompImageInfos, emptyCompInfo, compIdNameInfo, 512, &updateManager,
        job, &discovered.at(eid));
    localUpdater.componentActivationModifications.value = 0;
    ASSERT_TRUE(localUpdater.isLiveActivationSupported());

    // A refresh empties the entry, then the endpoint removal erases it. Stop
    // at the first check: a job that reads the entry must not read it erased.
    discovered.at(eid).clear();
    ASSERT_TRUE(localUpdater.isLiveActivationSupported());
    discovered.erase(eid);
    EXPECT_TRUE(localUpdater.isLiveActivationSupported());
}

TEST_F(DeviceUpdaterTest,
       isLiveActivationSupportedReturnsFalseWhenNoImmediateAndNoPackageRequest)
{
    using ApplyTimes = sdbusplus::xyz::openbmc_project::Software::server::
        ApplyTime::RequestedApplyTimes;

    updateManager.setRequestedApplyTime(ApplyTimes::OnReset);
    ComponentInfo selfContainedCompInfo{};
    selfContainedCompInfo[{10, 100}] = std::make_tuple(
        static_cast<uint8_t>(1), std::string("v"),
        static_cast<uint16_t>(1 << PLDM_ACTIVATION_SELF_CONTAINED));
    ComponentImageInfos localCompImageInfos = compImageInfos;
    std::get<static_cast<size_t>(
        ComponentImageInfoPos::ReqCompActivationMethodPos)>(
        localCompImageInfos[0])
        .reset();

    DeviceUpdater localUpdater(
        eid, packageBytes.data(), packageBytes.size(), fwDeviceIDRecord,
        localCompImageInfos, selfContainedCompInfo, compIdNameInfo, 512,
        &updateManager);
    localUpdater.componentActivationModifications.value =
        (1 << PLDM_ACTIVATION_SELF_CONTAINED);

    EXPECT_FALSE(localUpdater.isLiveActivationSupported());
}

TEST_F(DeviceUpdaterTest, mixedApplyResultsKeepExplicitOverrideVeto)
{
    // A reports 0x01 without self-contained, B reports 0x00: A's override must
    // still veto the self-contained activation the package requests. The
    // apply time is not Immediate, under which the veto does not apply.
    using ApplyTimes = sdbusplus::xyz::openbmc_project::Software::server::
        ApplyTime::RequestedApplyTimes;
    updateManager.setRequestedApplyTime(ApplyTimes::OnReset);

    constexpr uint16_t selfContainedOrAc =
        (1 << PLDM_ACTIVATION_SELF_CONTAINED) |
        (1 << PLDM_ACTIVATION_AC_POWER_CYCLE);
    constexpr uint16_t acOnly = 1 << PLDM_ACTIVATION_AC_POWER_CYCLE;

    FirmwareDeviceIDRecord localRecord = fwDeviceIDRecord;
    std::get<ApplicableComponents>(localRecord) = {0, 1};
    ComponentImageInfos localCompImageInfos{compImageInfos[0],
                                            compImageInfos[0]};
    std::get<static_cast<size_t>(ComponentImageInfoPos::CompIdentifierPos)>(
        localCompImageInfos[1]) = 101;
    ComponentInfo localCompInfo{};
    for (auto& comp : localCompImageInfos)
    {
        std::get<static_cast<size_t>(
            ComponentImageInfoPos::ReqCompActivationMethodPos)>(comp)
            .set(PLDM_ACTIVATION_SELF_CONTAINED);
        localCompInfo[getCompKey(comp)] = std::make_tuple(
            static_cast<uint8_t>(1), std::string("v"), selfContainedOrAc);
    }

    DeviceUpdater localUpdater(eid, packageBytes.data(), packageBytes.size(),
                               localRecord, localCompImageInfos, localCompInfo,
                               compIdNameInfo, 512, &updateManager);
    ComponentUpdater componentA(
        eid, packageBytes.data(), packageBytes.size(), localRecord,
        localCompImageInfos, localUpdater.compInfo, compIdNameInfo, 512,
        &updateManager, &localUpdater, 0);
    ComponentUpdater componentB(
        eid, packageBytes.data(), packageBytes.size(), localRecord,
        localCompImageInfos, localUpdater.compInfo, compIdNameInfo, 512,
        &updateManager, &localUpdater, 1);

    componentA.applyCompleteSucceededStatusHandler("v1", bitfield16_t{acOnly});
    componentB.applyCompleteSucceededStatusHandler("v1", bitfield16_t{});

    EXPECT_FALSE(localUpdater.isLiveActivationSupported());
    // The device-wide override applies to both components, as on develop.
    EXPECT_EQ(localUpdater.awaitToActivateMethods(0).value, acOnly);
    EXPECT_EQ(localUpdater.awaitToActivateMethods(1).value, acOnly);
}

TEST_F(DeviceUpdaterTest, awaitToActivateMethodsUseAdvertisedWithoutOverride)
{
    // DGXOPENBMC-22512: 0x00 carries no methods, so report the advertised ones.
    ComponentInfo localCompInfo{};
    localCompInfo[{10, 100}] = std::make_tuple(
        static_cast<uint8_t>(1), std::string("v"),
        static_cast<uint16_t>((1 << PLDM_ACTIVATION_DC_POWER_CYCLE) |
                              (1 << PLDM_ACTIVATION_AC_POWER_CYCLE)));
    DeviceUpdater localUpdater(eid, packageBytes.data(), packageBytes.size(),
                               fwDeviceIDRecord, compImageInfos, localCompInfo,
                               compIdNameInfo, 512, &updateManager);

    EXPECT_EQ(updateManager.getActivationMethod(
                  localUpdater.awaitToActivateMethods(0)),
              "DC power cycle or AC power cycle");
}

TEST_F(DeviceUpdaterTest, awaitToActivateMethodsOmitSelfContained)
{
    ComponentInfo localCompInfo{};
    localCompInfo[{10, 100}] = std::make_tuple(
        static_cast<uint8_t>(1), std::string("v"),
        static_cast<uint16_t>((1 << PLDM_ACTIVATION_SELF_CONTAINED) |
                              (1 << PLDM_ACTIVATION_AC_POWER_CYCLE)));
    DeviceUpdater localUpdater(eid, packageBytes.data(), packageBytes.size(),
                               fwDeviceIDRecord, compImageInfos, localCompInfo,
                               compIdNameInfo, 512, &updateManager);

    EXPECT_EQ(localUpdater.awaitToActivateMethods(0).value,
              1 << PLDM_ACTIVATION_AC_POWER_CYCLE);
}

TEST_F(DeviceUpdaterTest, awaitToActivateMethodsPreferExplicitOverride)
{
    ComponentInfo localCompInfo{};
    localCompInfo[{10, 100}] = std::make_tuple(
        static_cast<uint8_t>(1), std::string("v"),
        static_cast<uint16_t>(1 << PLDM_ACTIVATION_AC_POWER_CYCLE));
    DeviceUpdater localUpdater(eid, packageBytes.data(), packageBytes.size(),
                               fwDeviceIDRecord, compImageInfos, localCompInfo,
                               compIdNameInfo, 512, &updateManager);
    localUpdater.componentActivationModifications.value =
        1 << PLDM_ACTIVATION_SYSTEM_REBOOT;

    EXPECT_EQ(localUpdater.awaitToActivateMethods(0).value,
              1 << PLDM_ACTIVATION_SYSTEM_REBOOT);
}

TEST_F(DeviceUpdaterTest, awaitToActivateMethodsUnknownComponentReturnsNone)
{
    ComponentInfo emptyCompInfo{};
    DeviceUpdater localUpdater(eid, packageBytes.data(), packageBytes.size(),
                               fwDeviceIDRecord, compImageInfos, emptyCompInfo,
                               compIdNameInfo, 512, &updateManager);

    EXPECT_EQ(localUpdater.awaitToActivateMethods(0).value, 0);
}

TEST_F(DeviceUpdaterTest, awaitToActivateMethodsSkipLookupForDownstream)
{
    // compInfo is the FDP's table; a key collision must not leak its methods.
    ComponentInfo fdpCompInfo{};
    fdpCompInfo[{10, 100}] = std::make_tuple(
        static_cast<uint8_t>(1), std::string("v"),
        static_cast<uint16_t>(1 << PLDM_ACTIVATION_AC_POWER_CYCLE));
    DeviceUpdater localUpdater(
        eid, packageBytes.data(), packageBytes.size(), fwDeviceIDRecord,
        compImageInfos, fdpCompInfo, compIdNameInfo, 512, &updateManager,
        DownstreamUpdateJob{});

    EXPECT_EQ(localUpdater.awaitToActivateMethods(0).value, 0);
}

TEST_F(DeviceUpdaterTest, staleComponentCompletionIsIgnored)
{
    // A stale timer can replay component 0's completion after the device
    // updater has already advanced to component 1; it must not advance
    // componentIndex a second time.
    deviceUpdater.componentIndex = 1;

    auto co = deviceUpdater.updateComponentCompletion(
        0, ComponentUpdateStatus::UpdateFailed);
    auto rc = stdexec::sync_wait(std::move(co));
    ASSERT_TRUE(rc.has_value());
    EXPECT_EQ(std::get<0>(*rc), PLDM_SUCCESS);
    EXPECT_EQ(deviceUpdater.componentIndex, 1u);
    EXPECT_TRUE(deviceUpdater.componentUpdaterMap.empty());
}

TEST_F(DeviceUpdaterTest, duplicateComponentCompletionIsIgnored)
{
    deviceUpdater.completedComponentIndices.insert(0);

    auto co = deviceUpdater.updateComponentCompletion(
        0, ComponentUpdateStatus::UpdateFailed);
    auto rc = stdexec::sync_wait(std::move(co));
    ASSERT_TRUE(rc.has_value());
    EXPECT_EQ(std::get<0>(*rc), PLDM_SUCCESS);
    EXPECT_EQ(deviceUpdater.componentIndex, 0u);
    EXPECT_TRUE(deviceUpdater.componentUpdaterMap.empty());
}

TEST_F(DeviceUpdaterTest, componentTableResponseUsesItsOwnOffset)
{
    class RecordingManager : public UpdateManagerBase
    {
      public:
        using UpdateManagerBase::UpdateManagerBase;
        void markComponentUpdateCompleted() override {}
        software::Activation::Activations activatePackage() override
        {
            return software::Activation::Activations::Ready;
        }
        void resetActivationState() override {}
        std::vector<size_t> responseOffsets;
        std::vector<size_t> errorOffsets;
        void createPassComponentTableResponseMessage(
            mctp_eid_t, const FirmwareDeviceIDRecord&, size_t offset,
            uint8_t) override
        {
            responseOffsets.push_back(offset);
        }
        void createMessageRegistryResourceErrors(
            mctp_eid_t, const FirmwareDeviceIDRecord&, size_t offset,
            const std::string&, const std::string&, const std::string&,
            bool = false) override
        {
            errorOffsets.push_back(offset);
        }
        void updateDeviceCompletion(mctp_eid_t, bool,
                                    std::vector<std::string> = {}) override
        {}
    };
    // This recording manager needs no second D-Bus Update object at the
    // same path as the fixture's UpdateManager.
    RecordingManager manager(event, reqHandler, instanceIdDb, true);
    auto record = fwDeviceIDRecord;
    std::get<ApplicableComponents>(record) = {0, 1};
    auto images = compImageInfos;
    images.push_back(images.front());
    std::get<static_cast<size_t>(ComponentImageInfoPos::CompIdentifierPos)>(
        images.back()) = 101;
    DeviceUpdater updater(eid, packageBytes.data(), packageBytes.size(), record,
                          images, compInfo, compIdNameInfo, 512, &manager);
    updater.numComponents = 2;
    ASSERT_EQ(updater.componentIndex, 0U);

    std::array<uint8_t,
               sizeof(pldm_msg_hdr) + sizeof(pldm_pass_component_table_resp)>
        response{};
    response[sizeof(pldm_msg_hdr) + 1] = PLDM_CR_COMP_MAY_BE_UPDATEABLE;
    response.back() = PLDM_CRC_COMP_NOT_SUPPORTED;
    const auto* message = reinterpret_cast<const pldm_msg*>(response.data());
    auto result = stdexec::sync_wait(updater.processPassCompTableResponse(
        eid, message, sizeof(pldm_pass_component_table_resp), 0, 1));
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(std::get<0>(*result), PLDM_SUCCESS);
    EXPECT_EQ(manager.responseOffsets, (std::vector<size_t>{1}));
    EXPECT_EQ(updater.componentIndex, 0U);

    response[sizeof(pldm_msg_hdr)] = PLDM_ERROR;
    result = stdexec::sync_wait(updater.processPassCompTableResponse(
        eid, message, sizeof(pldm_pass_component_table_resp), 0, 1));
    ASSERT_TRUE(result.has_value());
#ifdef OEM_NVIDIA
    EXPECT_TRUE(manager.errorOffsets.empty());
#else
    EXPECT_EQ(manager.errorOffsets, (std::vector<size_t>{1}));
#endif
    EXPECT_EQ(updater.componentIndex, 0U);
}

namespace
{
// Records every result a device updater reports. No D-Bus Update object.
class CompletionRecorder : public UpdateManagerBase
{
  public:
    using UpdateManagerBase::UpdateManagerBase;
    std::vector<bool> completions;
    void markComponentUpdateCompleted() override {}
    software::Activation::Activations activatePackage() override
    {
        return software::Activation::Activations::Ready;
    }
    void resetActivationState() override {}
    void updateDeviceCompletion(mctp_eid_t, bool status,
                                std::vector<std::string> = {}) override
    {
        completions.push_back(status);
    }
    void createMessageRegistry(
        mctp_eid_t, const FirmwareDeviceIDRecord&, size_t, const std::string&,
        const std::string& = {},
        pldm_firmware_update_commands =
            static_cast<pldm_firmware_update_commands>(0),
        uint8_t = 0) override
    {}
    void createMessageRegistryResourceErrors(
        mctp_eid_t, const FirmwareDeviceIDRecord&, size_t, const std::string&,
        const std::string&, const std::string&, bool = false) override
    {}
};
} // namespace

class DeviceCompletionTest : public DeviceUpdaterTest
{
  protected:
    DeviceCompletionTest() :
        manager(event, reqHandler, instanceIdDb, true),
        record(fwDeviceIDRecord), images(compImageInfos)
    {
        std::get<ApplicableComponents>(record) = {0, 1};
        images.push_back(images.front());
        std::get<static_cast<size_t>(ComponentImageInfoPos::CompIdentifierPos)>(
            images.back()) = 101;
    }

    std::unique_ptr<DeviceUpdater> makeUpdater()
    {
        auto updater = std::make_unique<DeviceUpdater>(
            eid, packageBytes.data(), packageBytes.size(), record, images,
            compInfo, compIdNameInfo, 512, &manager);
        updater->numComponents = 2;
        return updater;
    }

    void addComponentUpdater(DeviceUpdater& updater, size_t index)
    {
        updater.componentUpdaterMap.emplace(
            index,
            std::make_pair(std::make_unique<ComponentUpdater>(
                               eid, packageBytes.data(), packageBytes.size(),
                               record, images, compInfo, compIdNameInfo, 512,
                               &manager, &updater, index),
                           false));
    }

    // Commands of the requests that wait for a response.
    std::vector<uint8_t> pendingCommands() const
    {
        std::vector<uint8_t> commands;
        for (const auto& [key, value] : reqHandler.handlers)
        {
            static_cast<void>(value);
            if (!reqHandler.removeRequestContainer.contains(key))
            {
                commands.push_back(key.command);
            }
        }
        return commands;
    }

    // Let every request still in flight time out, as an absent FD would.
    void expireUntilIdle()
    {
        for (int i = 0; i < 16; ++i)
        {
            flushReadyEvents();
            if (!requesterPending())
            {
                return;
            }
            expireOutstandingRequests();
        }
    }

    CompletionRecorder manager;
    FirmwareDeviceIDRecord record;
    ComponentImageInfos images;
};

TEST_F(DeviceCompletionTest, failedComponentDoesNotCompleteDeviceEarly)
{
    auto updater = makeUpdater();
    addComponentUpdater(*updater, 0);

    updater->componentUpdaterMap[0].first->updateComponentComplete(
        ComponentUpdateStatus::UpdateFailed);

    // The second component is in flight, so the device is not finished.
    EXPECT_EQ(updater->componentIndex, 1U);
    EXPECT_TRUE(requesterPending());
    EXPECT_TRUE(manager.completions.empty());

    expireUntilIdle();
    ASSERT_FALSE(requesterPending());
    EXPECT_EQ(manager.completions, (std::vector<bool>{false}));
}

TEST_F(DeviceCompletionTest, failedComponentFailsDeviceAfterActivation)
{
    auto updater = makeUpdater();
    // Component 0 was applied; component 1 is the last one.
    updater->componentUpdaterMap.emplace(0, std::make_pair(nullptr, true));
    updater->completedComponentIndices.insert(0);
    updater->componentIndex = 1;
    addComponentUpdater(*updater, 1);

    updater->componentUpdaterMap[1].first->updateComponentComplete(
        ComponentUpdateStatus::UpdateFailed);

    // ActivateFirmware for the applied component is in flight.
    EXPECT_TRUE(requesterPending());
    EXPECT_TRUE(manager.completions.empty());

    std::array<uint8_t,
               sizeof(pldm_msg_hdr) + sizeof(pldm_activate_firmware_resp)>
        response{};
    auto result = stdexec::sync_wait(updater->processActivateFirmwareResponse(
        eid, reinterpret_cast<const pldm_msg*>(response.data()),
        sizeof(pldm_activate_firmware_resp), 0));
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(std::get<0>(*result), PLDM_SUCCESS);
    EXPECT_EQ(manager.completions, (std::vector<bool>{false}));

    // The request that is still pending fails later; it must not report again.
    expireUntilIdle();
    ASSERT_FALSE(requesterPending());
    EXPECT_EQ(manager.completions, (std::vector<bool>{false}));
}

TEST_F(DeviceCompletionTest, activationTransportErrorReportsFailedDevice)
{
    auto updater = makeUpdater();
    // Component 0 was applied; component 1 is the last one and fails.
    updater->componentUpdaterMap.emplace(0, std::make_pair(nullptr, true));
    updater->completedComponentIndices.insert(0);
    updater->componentIndex = 1;
    addComponentUpdater(*updater, 1);
    updater->componentUpdaterMap[1].first->updateComponentComplete(
        ComponentUpdateStatus::UpdateFailed);
    ASSERT_TRUE(requesterPending());
    ASSERT_TRUE(manager.completions.empty());

    // ActivateFirmware ends with an MCTP transport error.
    pldm::transport::MctpError transportError{};
    transportError.direction = MCTP_DIR_TX;
    transportError.dest_eid = eid;
    transportError.error_code = EHOSTUNREACH;
    transportError.binding = MCTP_BINDING_UNKNOWN;
    transportError.msg_type = MCTP_MSG_TYPE_PLDM;
    transportError.payload_len = 4;
    transportError.payload[1] = PLDM_FWUP;
    reqHandler.storeTransportError(transportError);
    expireOutstandingRequests();
    flushReadyEvents();

    // CancelUpdate goes out before the device reports its result.
    EXPECT_FALSE(reqHandler.hasTransportError(eid));
    ASSERT_EQ(pendingCommands(), (std::vector<uint8_t>{PLDM_CANCEL_UPDATE}));
    EXPECT_TRUE(manager.completions.empty());

    expireUntilIdle();
    ASSERT_FALSE(requesterPending());
    EXPECT_EQ(manager.completions, (std::vector<bool>{false}));
    EXPECT_EQ(updater->deviceUpdaterState.current,
              DeviceUpdaterSequence::Invalid);
}

TEST_F(DeviceCompletionTest, requestUpdateErrorReportsDeviceOnce)
{
    auto updater = makeUpdater();
    updater->startFwUpdateFlow();
    flushReadyEvents();
    ASSERT_EQ(reqHandler.handlers.size(), 1U);
    const auto key = reqHandler.handlers.begin()->first;
    ASSERT_EQ(key.command, PLDM_REQUEST_UPDATE);

    std::array<uint8_t, sizeof(pldm_msg_hdr) + sizeof(pldm_request_update_resp)>
        response{};
    response[sizeof(pldm_msg_hdr)] = PLDM_FWUP_ALREADY_IN_UPDATE_MODE;
    reqHandler.handleResponse(
        key.eid, key.instanceId, key.type, key.command,
        reinterpret_cast<const pldm_msg*>(response.data()),
        sizeof(pldm_request_update_resp));
    expireUntilIdle();

    ASSERT_FALSE(requesterPending());
    EXPECT_EQ(manager.completions, (std::vector<bool>{false}));
    finalizeAsyncHandle(updater->deviceUpdaterHandle);
}

#ifdef OEM_NVIDIA
namespace
{
// No D-Bus update object: record legacy calls independently of parser state.
class DeviceDiagnosticManager : public UpdateManagerBase
{
  public:
    using UpdateManagerBase::UpdateManagerBase;
    size_t legacyCalls = 0;
    size_t completions = 0;
    bool completionStatus = true;
    std::string getDeviceName(mctp_eid_t) const override
    {
        return "NvBMC";
    }
    void markComponentUpdateCompleted() override {}
    software::Activation::Activations activatePackage() override
    {
        return software::Activation::Activations::Ready;
    }
    void resetActivationState() override {}
    void updateDeviceCompletion(mctp_eid_t, bool success,
                                std::vector<std::string> = {}) override
    {
        ++completions;
        completionStatus = success;
    }
    void createMessageRegistry(
        mctp_eid_t, const FirmwareDeviceIDRecord&, size_t, const std::string&,
        const std::string& = {},
        pldm_firmware_update_commands =
            static_cast<pldm_firmware_update_commands>(0),
        uint8_t = 0) override
    {
        ++legacyCalls;
    }
    void createMessageRegistryResourceErrors(
        mctp_eid_t, const FirmwareDeviceIDRecord&, size_t, const std::string&,
        const std::string&, const std::string&, bool = false) override
    {
        ++legacyCalls;
    }
};
} // namespace

TEST_F(DeviceUpdaterTest, passComponentTableFailuresReportOneDeviceDiagnostic)
{
    DeviceDiagnosticManager manager(event, reqHandler, instanceIdDb, true);
    auto record = fwDeviceIDRecord;
    std::get<ApplicableComponents>(record) = {0, 1};
    DeviceUpdater updater(eid, packageBytes.data(), packageBytes.size(), record,
                          compImageInfos, compInfo, compIdNameInfo, 512,
                          &manager);
    auto& connection =
        utils::RecordingAsioConnectionProvider::getAsioConnection();
    struct TestCase
    {
        uint8_t code;
        const char* messageId;
        const char* reason;
    };
    const std::array cases{
        TestCase{PLDM_FWUP_NOT_IN_UPDATE_MODE,
                 "NvidiaUpdate.1.4.PLDMCommandFailed",
                 "PLDM_FWUP_NOT_IN_UPDATE_MODE (0x80)"},
        TestCase{PLDM_FWUP_PACKAGE_DATA_ERROR,
                 "NvidiaUpdate.1.4.PLDMCommandFailed",
                 "PLDM_FWUP_PACKAGE_DATA_ERROR (0x93)"},
        TestCase{PLDM_ERROR_INVALID_DATA,
                 "NvidiaUpdate.1.4.PLDMCommandInputInvalid",
                 "PLDM_ERROR_INVALID_DATA (0x02)"},
        TestCase{PLDM_ERROR_INVALID_LENGTH,
                 "NvidiaUpdate.1.4.PLDMCommandInputInvalid",
                 "PLDM_ERROR_INVALID_LENGTH (0x03)"},
        TestCase{PLDM_ERROR_NOT_READY, "NvidiaUpdate.1.4.PLDMCommandFailed",
                 "PLDM_ERROR_NOT_READY (0x04)"},
        TestCase{PLDM_ERROR, "NvidiaUpdate.1.4.PLDMCommandFailed",
                 "PLDM_ERROR (0x01)"},
        TestCase{PLDM_FWUP_INVALID_STATE_FOR_COMMAND,
                 "NvidiaUpdate.1.4.PLDMCommandFailed",
                 "PLDM_FWUP_INVALID_STATE_FOR_COMMAND (0x84)"},
        TestCase{0xFE, "NvidiaUpdate.1.4.PLDMCommandFailed", "0xFE"}};
    const std::array<uint8_t, 4> request{0x01, 0x05, PLDM_PASS_COMPONENT_TABLE,
                                         0x00};
    for (const auto& test : cases)
    {
        SCOPED_TRACE(test.reason);
        connection->reset();
        manager.legacyCalls = 0;
        manager.completions = 0;
        updater.completionReported = false;
        std::array<uint8_t, sizeof(pldm_msg_hdr) +
                                sizeof(pldm_pass_component_table_resp)>
            response{};
        response[sizeof(pldm_msg_hdr)] = test.code;
        auto result = stdexec::sync_wait(updater.processPassCompTableResponse(
            eid, reinterpret_cast<const pldm_msg*>(response.data()),
            sizeof(pldm_pass_component_table_resp), 0, 1, request));
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(std::get<0>(*result), PLDM_ERROR);
        ASSERT_EQ(connection->loggingCalls.size(), 1U);
        const auto& log = connection->loggingCalls.front();
        EXPECT_EQ(log.messageId, test.messageId);
        std::string args = "PassComponentTable,NvBMC,";
        args += test.reason;
        if (test.code == PLDM_ERROR_INVALID_DATA ||
            test.code == PLDM_ERROR_INVALID_LENGTH)
        {
            args += ",01 05 13 00";
        }
        EXPECT_EQ(log.additionalData.at("REDFISH_MESSAGE_ARGS"), args);
        EXPECT_EQ(log.severity,
                  "xyz.openbmc_project.Logging.Entry.Level.Critical");
        EXPECT_EQ(manager.legacyCalls, 0U);
        EXPECT_EQ(manager.completions, 1U);
        EXPECT_FALSE(manager.completionStatus);
        EXPECT_EQ(updater.deviceUpdaterState.current,
                  DeviceUpdaterSequence::Invalid);
    }
    connection->reset();
}

TEST_F(DeviceUpdaterTest,
       passComponentTableDecodeRetriesReportOneDeviceDiagnosticAtExhaustion)
{
    DeviceDiagnosticManager manager(event, reqHandler, instanceIdDb, true);
    auto record = fwDeviceIDRecord;
    std::get<ApplicableComponents>(record) = {0, 1};
    DeviceUpdater updater(eid, packageBytes.data(), packageBytes.size(), record,
                          compImageInfos, compInfo, compIdNameInfo, 512,
                          &manager);
    auto& connection =
        utils::RecordingAsioConnectionProvider::getAsioConnection();
    connection->reset();
    const std::array<uint8_t, sizeof(pldm_msg_hdr)> response{
        0x01, 0x05, PLDM_PASS_COMPONENT_TABLE};
    for (uint8_t retry = 0; retry <= maxDecodeFailureRetries; ++retry)
    {
        SCOPED_TRACE(retry);
        auto result = stdexec::sync_wait(updater.processPassCompTableResponse(
            eid, reinterpret_cast<const pldm_msg*>(response.data()), 0, retry,
            1));
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(std::get<0>(*result), PLDM_ERROR_INVALID_DATA);
        EXPECT_EQ(connection->loggingCalls.size(),
                  retry == maxDecodeFailureRetries ? 1U : 0U);
        EXPECT_EQ(manager.legacyCalls, 0U);
        EXPECT_EQ(manager.completions,
                  retry == maxDecodeFailureRetries ? 1U : 0U);
    }
    ASSERT_EQ(connection->loggingCalls.size(), 1U);
    const auto& log = connection->loggingCalls.front();
    EXPECT_EQ(log.messageId, "NvidiaUpdate.1.4.PLDMCommandDecodingFailed");
    EXPECT_EQ(
        log.additionalData.at("REDFISH_MESSAGE_ARGS"),
        "PassComponentTable,NvBMC,PLDM_ERROR_INVALID_DATA (0x02),01 05 13");
    EXPECT_EQ(log.severity, "xyz.openbmc_project.Logging.Entry.Level.Critical");
    EXPECT_FALSE(manager.completionStatus);
    EXPECT_EQ(updater.deviceUpdaterState.current,
              DeviceUpdaterSequence::Invalid);
    connection->reset();
}

TEST_F(DeviceUpdaterTest, requestUpdateFailureReportsOnceForMultipleComponents)
{
    DeviceDiagnosticManager manager(event, reqHandler, instanceIdDb, true);
    auto record = fwDeviceIDRecord;
    std::get<ApplicableComponents>(record) = {0, 1};
    DeviceUpdater updater(eid, packageBytes.data(), packageBytes.size(), record,
                          compImageInfos, compInfo, compIdNameInfo, 512,
                          &manager);
    auto& connection =
        utils::RecordingAsioConnectionProvider::getAsioConnection();
    const std::vector<std::pair<uint8_t, std::string>> cases{
        {PLDM_FWUP_UNABLE_TO_INITIATE_UPDATE,
         "FirmwareDeviceUnableToEnterUpdateMode"},
        {PLDM_FWUP_INVALID_STATE_FOR_COMMAND, "PLDMCommandFailed"},
        {PLDM_FWUP_ALREADY_IN_UPDATE_MODE, "FirmwareDeviceAlreadyInUpdateMode"},
        {PLDM_FWUP_RETRY_REQUEST_UPDATE, "FirmwareUpdateRetryRequested"},
        {PLDM_ERROR_INVALID_DATA, "PLDMCommandInputInvalid"},
        {PLDM_ERROR_INVALID_LENGTH, "PLDMCommandInputInvalid"},
        {PLDM_ERROR_NOT_READY, "PLDMDeviceNotReady"},
        {PLDM_ERROR, "PLDMCommandFailed"},
        {0xFE, "PLDMCommandFailed"}};
    for (const auto& [code, suffix] : cases)
    {
        SCOPED_TRACE(suffix);
        connection->reset();
        std::array<uint8_t, sizeof(pldm_msg_hdr) + 4> response{};
        response[sizeof(pldm_msg_hdr)] = code;
        auto result = stdexec::sync_wait(updater.processRequestUpdateResponse(
            eid, reinterpret_cast<const pldm_msg*>(response.data()), 4, 0));
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(std::get<0>(*result), PLDM_ERROR);
        ASSERT_EQ(connection->loggingCalls.size(), 1U);
        EXPECT_EQ(connection->loggingCalls.front().messageId,
                  "NvidiaUpdate.1.4." + suffix);
        EXPECT_NE(connection->loggingCalls.front()
                      .additionalData.at("REDFISH_MESSAGE_ARGS")
                      .find("NvBMC"),
                  std::string::npos);
        EXPECT_EQ(manager.legacyCalls, 0U);
        EXPECT_FALSE(manager.completionStatus);
    }
    connection->reset();
    // Decode retries emit nothing until the final attempt.
    const std::array<uint8_t, sizeof(pldm_msg_hdr)> malformed{};
    for (uint8_t retry = 0; retry <= maxDecodeFailureRetries; ++retry)
    {
        auto result = stdexec::sync_wait(updater.processRequestUpdateResponse(
            eid, reinterpret_cast<const pldm_msg*>(malformed.data()), 0,
            retry));
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(std::get<0>(*result), PLDM_ERROR_INVALID_DATA);
        EXPECT_EQ(connection->loggingCalls.size(),
                  retry == maxDecodeFailureRetries ? 1U : 0U);
    }
    ASSERT_EQ(connection->loggingCalls.size(), 1U);
    EXPECT_EQ(connection->loggingCalls.front().messageId,
              "NvidiaUpdate.1.4.PLDMCommandDecodingFailed");
    EXPECT_EQ(manager.legacyCalls, 0U);
    connection->reset();
    updater.reportCommandFailure(PLDM_REQUEST_UPDATE,
                                 diagnostics::FailureStage::timeout,
                                 PLDM_ERROR_NOT_READY);
    ASSERT_EQ(connection->loggingCalls.size(), 1U);
    EXPECT_EQ(connection->loggingCalls.front().messageId,
              "NvidiaUpdate.1.4.PLDMCommandResponseTimedOut");
    connection->reset();
}

TEST_F(DeviceUpdaterTest, activationFailureReportsOnceForMultipleComponents)
{
    DeviceDiagnosticManager manager(event, reqHandler, instanceIdDb, true);
    auto record = fwDeviceIDRecord;
    std::get<ApplicableComponents>(record) = {0, 1, 2};
    DeviceUpdater updater(eid, packageBytes.data(), packageBytes.size(), record,
                          compImageInfos, compInfo, compIdNameInfo, 512,
                          &manager);
    // A failed first component must not hide the remaining device diagnostic.
    updater.componentUpdaterMap.emplace(0, std::make_pair(nullptr, false));
    auto& connection =
        utils::RecordingAsioConnectionProvider::getAsioConnection();
    const std::vector<std::pair<uint8_t, std::string>> cases{
        {PLDM_FWUP_INCOMPLETE_UPDATE, "FirmwareDeviceUpdateIncomplete"},
        {PLDM_FWUP_SELF_CONTAINED_ACTIVATION_NOT_PERMITTED,
         "SelfContainedActivationNotPermitted"},
        {PLDM_ERROR_INVALID_DATA, "PLDMCommandInputInvalid"},
        {PLDM_ERROR_INVALID_LENGTH, "PLDMCommandInputInvalid"},
        {PLDM_ERROR, "PLDMCommandFailed"},
        {0xFE, "PLDMCommandFailed"}};
    for (const auto& [code, suffix] : cases)
    {
        SCOPED_TRACE(suffix);
        connection->reset();
        std::array<uint8_t, sizeof(pldm_msg_hdr) + 3> response{};
        response[sizeof(pldm_msg_hdr)] = code;
        auto result =
            stdexec::sync_wait(updater.processActivateFirmwareResponse(
                eid, reinterpret_cast<const pldm_msg*>(response.data()), 3, 0));
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(std::get<0>(*result), PLDM_ERROR);
        ASSERT_EQ(connection->loggingCalls.size(), 1U);
        EXPECT_EQ(connection->loggingCalls.front().messageId,
                  "NvidiaUpdate.1.4." + suffix);
        EXPECT_NE(connection->loggingCalls.front()
                      .additionalData.at("REDFISH_MESSAGE_ARGS")
                      .find("NvBMC"),
                  std::string::npos);
        EXPECT_EQ(manager.legacyCalls, 0U);
        EXPECT_FALSE(manager.completionStatus);
    }
    connection->reset();
    const std::array<uint8_t, sizeof(pldm_msg_hdr)> malformed{};
    for (uint8_t retry = 0; retry <= maxDecodeFailureRetries; ++retry)
    {
        auto result =
            stdexec::sync_wait(updater.processActivateFirmwareResponse(
                eid, reinterpret_cast<const pldm_msg*>(malformed.data()), 0,
                retry));
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(std::get<0>(*result), PLDM_ERROR_INVALID_DATA);
        EXPECT_EQ(connection->loggingCalls.size(),
                  retry == maxDecodeFailureRetries ? 1U : 0U);
    }
    ASSERT_EQ(connection->loggingCalls.size(), 1U);
    EXPECT_EQ(connection->loggingCalls.front().messageId,
              "NvidiaUpdate.1.4.PLDMCommandDecodingFailed");
    EXPECT_EQ(manager.legacyCalls, 0U);
    for (const auto message :
         {NvidiaUpdateMessage::selfContainedActivationStatusCheckFailed,
          NvidiaUpdateMessage::selfContainedActivationFailed,
          NvidiaUpdateMessage::selfContainedActivationTimedOut})
    {
        connection->reset();
        EXPECT_TRUE(updater.reportActivationFailure(message, "test status"));
        ASSERT_EQ(connection->loggingCalls.size(), 1U);
        EXPECT_EQ(connection->loggingCalls.front().messageId,
                  getNvidiaUpdateMessageDefinition(message)->messageId);
    }
    updater.componentUpdaterMap.emplace(1, std::make_pair(nullptr, false));
    updater.componentUpdaterMap.emplace(2, std::make_pair(nullptr, false));
    connection->reset();
    EXPECT_FALSE(updater.reportActivationFailure(
        NvidiaUpdateMessage::selfContainedActivationFailed, "already failed"));
    updater.reportCommandFailure(PLDM_ACTIVATE_FIRMWARE,
                                 diagnostics::FailureStage::completion,
                                 PLDM_ERROR);
    EXPECT_TRUE(connection->loggingCalls.empty());
    connection->reset();
}

TEST_F(DeviceUpdaterTest, immediateActivationPollCommandFailuresAreDeviceOnly)
{
    DeviceDiagnosticManager manager(event, reqHandler, instanceIdDb, true);
    auto record = fwDeviceIDRecord;
    std::get<ApplicableComponents>(record) = {0, 1, 2};
    DeviceUpdater updater(eid, packageBytes.data(), packageBytes.size(), record,
                          compImageInfos, compInfo, compIdNameInfo, 512,
                          &manager);
    updater.componentUpdaterMap.emplace(0, std::make_pair(nullptr, false));
    updater.componentUpdaterMap.emplace(1, std::make_pair(nullptr, true));
    updater.componentUpdaterMap.emplace(2, std::make_pair(nullptr, true));
    auto& connection =
        utils::RecordingAsioConnectionProvider::getAsioConnection();
    struct TestCase
    {
        diagnostics::FailureStage stage;
        int rc;
        std::string messageId;
        std::string arguments;
    };
    const std::array cases{
        TestCase{diagnostics::FailureStage::encoding, -22,
                 "NvidiaUpdate.1.4.PLDMCommandEncodingFailed",
                 "GetStatus,NvBMC,-22"},
        TestCase{diagnostics::FailureStage::decoding, PLDM_ERROR_INVALID_LENGTH,
                 "NvidiaUpdate.1.4.PLDMCommandDecodingFailed",
                 "GetStatus,NvBMC,PLDM_ERROR_INVALID_LENGTH (0x03),00 05 1B"},
        TestCase{diagnostics::FailureStage::timeout, PLDM_ERROR_NOT_READY,
                 "NvidiaUpdate.1.4.PLDMCommandResponseTimedOut",
                 "GetStatus,NvBMC"},
        TestCase{diagnostics::FailureStage::timeout, -5,
                 "NvidiaUpdate.1.4.SelfContainedActivationStatusCheckFailed",
                 "NvBMC,GetStatus request failed (rc=-5)"},
    };
    for (const auto& test : cases)
    {
        SCOPED_TRACE(test.messageId);
        connection->reset();
        updater.completionReported = false;
        EXPECT_TRUE(updater.reportImmediateActivationPollFailure(
            false, test.stage, test.rc, "00 05 1B"));
        ASSERT_EQ(connection->loggingCalls.size(), 1U);
        const auto& call = connection->loggingCalls.front();
        EXPECT_EQ(call.messageId, test.messageId);
        EXPECT_EQ(call.additionalData.at("REDFISH_MESSAGE_ARGS"),
                  test.arguments);
        EXPECT_EQ(call.severity,
                  "xyz.openbmc_project.Logging.Entry.Level.Critical");
        const auto completions = manager.completions;
        updater.completeImmediateActivationFailure(true);
        EXPECT_EQ(manager.completions, completions + 1);
        EXPECT_FALSE(manager.completionStatus);
        EXPECT_EQ(updater.deviceUpdaterState.current,
                  DeviceUpdaterSequence::Invalid);
        EXPECT_EQ(connection->loggingCalls.size(), 1U);
        EXPECT_EQ(manager.legacyCalls, 0U);

        // A device-health diagnostic already explains this same failure.
        connection->reset();
        EXPECT_TRUE(updater.reportImmediateActivationPollFailure(
            true, test.stage, test.rc));
        updater.completeImmediateActivationFailure(true);
        EXPECT_TRUE(connection->loggingCalls.empty());
        EXPECT_EQ(manager.legacyCalls, 0U);
    }
    updater.componentUpdaterMap.at(1).second = false;
    updater.componentUpdaterMap.at(2).second = false;
    connection->reset();
    EXPECT_FALSE(updater.reportImmediateActivationPollFailure(
        false, diagnostics::FailureStage::timeout, PLDM_ERROR_NOT_READY));
    EXPECT_TRUE(connection->loggingCalls.empty());
    // Even when all components failed earlier, do not recreate component logs.
    updater.completeImmediateActivationFailure(false);
    EXPECT_TRUE(connection->loggingCalls.empty());
    EXPECT_EQ(manager.legacyCalls, 0U);
}

TEST_F(DeviceUpdaterTest,
       immediateActivationPollResponseReportsOneDeviceFailure)
{
    DeviceDiagnosticManager manager(event, reqHandler, instanceIdDb, true);
    auto record = fwDeviceIDRecord;
    std::get<ApplicableComponents>(record) = {0, 1, 2};
    DeviceUpdater updater(eid, packageBytes.data(), packageBytes.size(), record,
                          compImageInfos, compInfo, compIdNameInfo, 512,
                          &manager);
    updater.componentUpdaterMap.emplace(0, std::make_pair(nullptr, false));
    updater.componentUpdaterMap.emplace(1, std::make_pair(nullptr, true));
    updater.componentUpdaterMap.emplace(2, std::make_pair(nullptr, true));
    auto& connection =
        utils::RecordingAsioConnectionProvider::getAsioConnection();
    std::array<uint8_t, sizeof(pldm_msg_hdr) + sizeof(pldm_get_status_resp)>
        response{};
    response[1] = PLDM_FWUP;
    response[2] = PLDM_GET_STATUS;
    const auto* message = reinterpret_cast<const pldm_msg*>(response.data());
    bool reported = false;
    connection->reset();
    EXPECT_EQ(updater.processSelfContainedActivationStatusResponse(
                  message, 0, reported, true),
              ActivationPollStatus::Failed);
    EXPECT_TRUE(reported);
    ASSERT_EQ(connection->loggingCalls.size(), 1U);
    EXPECT_EQ(connection->loggingCalls.front().messageId,
              "NvidiaUpdate.1.4.PLDMCommandDecodingFailed");
    EXPECT_EQ(connection->loggingCalls.front().additionalData.at(
                  "REDFISH_MESSAGE_ARGS"),
              "GetStatus,NvBMC,PLDM_ERROR_INVALID_DATA (0x02),00 05 1B");
    EXPECT_EQ(manager.legacyCalls, 0U);

    connection->reset();
    reported = false;
    response[sizeof(pldm_msg_hdr)] = PLDM_ERROR_NOT_READY;
    EXPECT_EQ(updater.processSelfContainedActivationStatusResponse(
                  message, sizeof(pldm_get_status_resp), reported, true),
              ActivationPollStatus::Failed);
    EXPECT_TRUE(reported);
    ASSERT_EQ(connection->loggingCalls.size(), 1U);
    EXPECT_EQ(connection->loggingCalls.front().messageId,
              "NvidiaUpdate.1.4.SelfContainedActivationStatusCheckFailed");
    EXPECT_EQ(connection->loggingCalls.front().additionalData.at(
                  "REDFISH_MESSAGE_ARGS"),
              "NvBMC,PLDM_ERROR_NOT_READY (0x04)");
    EXPECT_EQ(manager.legacyCalls, 0U);

    connection->reset();
    reported = false;
    response[sizeof(pldm_msg_hdr)] = PLDM_SUCCESS;
    // DOWNLOAD is a valid wire state, but unexpected during activation.
    response[sizeof(pldm_msg_hdr) + 1] = PLDM_FD_STATE_DOWNLOAD;
    response[sizeof(pldm_msg_hdr) + 3] = PLDM_FD_OPERATION_IN_PROGRESS;
    EXPECT_EQ(updater.processSelfContainedActivationStatusResponse(
                  message, sizeof(pldm_get_status_resp), reported, true),
              ActivationPollStatus::Failed);
    EXPECT_TRUE(reported);
    ASSERT_EQ(connection->loggingCalls.size(), 1U);
    EXPECT_EQ(connection->loggingCalls.front().messageId,
              "NvidiaUpdate.1.4.SelfContainedActivationFailed");
    EXPECT_EQ(connection->loggingCalls.front().additionalData.at(
                  "REDFISH_MESSAGE_ARGS"),
              "NvBMC,CurrentState=0x03; AuxState=0x00; AuxStateStatus=0x00");
    EXPECT_EQ(manager.legacyCalls, 0U);

    connection->reset();
    reported = false;
    response[sizeof(pldm_msg_hdr) + 1] = PLDM_FD_STATE_IDLE;
    response[sizeof(pldm_msg_hdr) + 3] =
        PLDM_FD_IDLE_LEARN_COMPONENTS_READ_XFER;
    EXPECT_EQ(updater.processSelfContainedActivationStatusResponse(
                  message, sizeof(pldm_get_status_resp), reported, true),
              ActivationPollStatus::Success);
    EXPECT_FALSE(reported);
    EXPECT_TRUE(connection->loggingCalls.empty());

    response[sizeof(pldm_msg_hdr) + 1] = PLDM_FD_STATE_ACTIVATE;
    response[sizeof(pldm_msg_hdr) + 3] = PLDM_FD_OPERATION_IN_PROGRESS;
    EXPECT_EQ(updater.processSelfContainedActivationStatusResponse(
                  message, sizeof(pldm_get_status_resp), reported, true),
              ActivationPollStatus::InProgress);
    EXPECT_TRUE(reported);
    ASSERT_EQ(connection->loggingCalls.size(), 1U);
    EXPECT_EQ(connection->loggingCalls.front().messageId,
              "NvidiaUpdate.1.4.SelfContainedActivationFailed");
    EXPECT_EQ(manager.legacyCalls, 0U);

    connection->reset();
    reported = false;
    EXPECT_EQ(updater.processSelfContainedActivationStatusResponse(
                  message, sizeof(pldm_get_status_resp), reported, false),
              ActivationPollStatus::InProgress);
    EXPECT_FALSE(reported);
    EXPECT_TRUE(connection->loggingCalls.empty());

    // Timed polling keeps its existing decode-failure reporting policy.
    EXPECT_EQ(updater.processSelfContainedActivationStatusResponse(
                  message, 0, reported, false),
              ActivationPollStatus::Failed);
    EXPECT_FALSE(reported);
    EXPECT_TRUE(connection->loggingCalls.empty());
    connection->reset();
}

TEST_F(DeviceUpdaterTest, activationTimeoutDiagnosticPrecedesDeviceCompletion)
{
    class SilentTransport : public PldmTransport
    {
      public:
        SilentTransport() : PldmTransport(NoInit{}) {}
        pldm_requester_rc_t sendMsg(pldm_tid_t, const void*, size_t) override
        {
            return PLDM_REQUESTER_SUCCESS;
        }
    } transport;
    class CompletionOrderManager : public DeviceDiagnosticManager
    {
      public:
        using DeviceDiagnosticManager::DeviceDiagnosticManager;
        void updateDeviceCompletion(
            mctp_eid_t endpoint, bool success,
            std::vector<std::string> names = {}) override
        {
            // Inspect the log at completion, rather than just its final state.
            const auto& calls =
                utils::RecordingAsioConnectionProvider::getAsioConnection()
                    ->loggingCalls;
            EXPECT_EQ(calls.size(), 1U);
            if (!calls.empty())
            {
                EXPECT_EQ(calls.front().messageId,
                          "NvidiaUpdate.1.4.PLDMCommandResponseTimedOut");
                EXPECT_EQ(
                    calls.front().additionalData.at("REDFISH_MESSAGE_ARGS"),
                    "ActivateFirmware,NvBMC");
            }
            DeviceDiagnosticManager::updateDeviceCompletion(endpoint, success,
                                                            std::move(names));
        }
    };
    requester::Handler<requester::Request> handler(
        &transport, event, instanceIdDb, false, seconds(1), 0, milliseconds(1));
    CompletionOrderManager manager(event, handler, instanceIdDb, true);
    DeviceUpdater updater(eid, packageBytes.data(), packageBytes.size(),
                          fwDeviceIDRecord, compImageInfos, compInfo,
                          compIdNameInfo, 512, &manager);
    auto& connection =
        utils::RecordingAsioConnectionProvider::getAsioConnection();
    connection->reset();
    std::optional<int> result;
    exec::async_scope scope;
    auto activate = [&]() -> exec::task<void> {
        result = co_await updater.sendActivateFirmwareRequest();
    };
    scope.spawn(activate());
    ASSERT_EQ(handler.handlers.size(), 1U);
    EXPECT_FALSE(result.has_value());
    const auto key = handler.handlers.begin()->first;
    EXPECT_EQ(key.command, PLDM_ACTIVATE_FIRMWARE);
    // The send succeeds but the FD never responds.
    handler.instanceIdExpiryCallBack(key);
    EXPECT_EQ(manager.completions, 0U);
    // CancelUpdate follows and gets no answer either.
    expireRequestsUntil(handler, [&result] { return result.has_value(); });
    stdexec::sync_wait(scope.on_empty());
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(*result, PLDM_ERROR_NOT_READY);
    EXPECT_EQ(manager.completions, 1U);
    EXPECT_FALSE(manager.completionStatus);
    EXPECT_EQ(manager.legacyCalls, 0U);
    EXPECT_EQ(connection->loggingCalls.size(), 1U);
    EXPECT_EQ(updater.deviceUpdaterState.current,
              DeviceUpdaterSequence::Invalid);
    connection->reset();
}

// The Immediate apply time asks for ISSU. A device that drops the
// self-contained method in ApplyComplete still gets the self-contained
// ActivateFirmware, and the task names each component that dropped it when
// its ApplyComplete arrives.
TEST_F(DeviceUpdaterTest, immediateKeepsSelfContainedRequestAfterApplyComplete)
{
    class CapturingTransport : public PldmTransport
    {
      public:
        CapturingTransport() : PldmTransport(NoInit{}) {}
        pldm_requester_rc_t sendMsg(pldm_tid_t, const void* tx,
                                    size_t len) override
        {
            const auto* bytes = static_cast<const uint8_t*>(tx);
            sent.assign(bytes, bytes + len);
            return PLDM_REQUESTER_SUCCESS;
        }
        std::vector<uint8_t> sent;
    } transport;
    class ImmediateManager : public DeviceDiagnosticManager
    {
      public:
        using DeviceDiagnosticManager::DeviceDiagnosticManager;
        bool isApplyTimeImmediate() const override
        {
            return true;
        }
        ComponentName getComponentName(mctp_eid_t,
                                       const FirmwareDeviceIDRecord&,
                                       size_t compIndex) override
        {
            return std::format("Component{}", compIndex);
        }
    };
    requester::Handler<requester::Request> handler(
        &transport, event, instanceIdDb, false, seconds(1), 0, milliseconds(1));
    ImmediateManager manager(event, handler, instanceIdDb, true);
    ComponentInfo selfContainedCompInfo{};
    selfContainedCompInfo[{10, 100}] = std::make_tuple(
        static_cast<uint8_t>(1), std::string("v"),
        static_cast<uint16_t>(1 << PLDM_ACTIVATION_SELF_CONTAINED));
    DeviceUpdater updater(eid, packageBytes.data(), packageBytes.size(),
                          fwDeviceIDRecord, compImageInfos,
                          selfContainedCompInfo, compIdNameInfo, 512, &manager);
    auto& connection =
        utils::RecordingAsioConnectionProvider::getAsioConnection();
    connection->reset();

    // Component 0 left the method out in ApplyComplete and is named in the
    // task right then; component 1 changed nothing and is not
    updater.accumulateActivationModifications(
        0, bitfield16_t{1 << PLDM_ACTIVATION_AUTOMATIC});
    updater.accumulateActivationModifications(1, bitfield16_t{});
#ifdef OEM_NVIDIA
    ASSERT_EQ(connection->loggingCalls.size(), 1U);
    EXPECT_EQ(connection->loggingCalls.front().messageId,
              "NvidiaUpdate.1.5.ISSUActivationMethodChanged");
    EXPECT_EQ(connection->loggingCalls.front().severity,
              "xyz.openbmc_project.Logging.Entry.Level.Critical");
    EXPECT_EQ(connection->loggingCalls.front().additionalData.at(
                  "REDFISH_MESSAGE_ARGS"),
              "Component0");
#endif
    connection->reset();

    std::optional<int> result;
    exec::async_scope scope;
    auto activate = [&]() -> exec::task<void> {
        result = co_await updater.sendActivateFirmwareRequest();
    };
    scope.spawn(activate());
    ASSERT_EQ(handler.handlers.size(), 1U);
    ASSERT_GT(transport.sent.size(), sizeof(pldm_msg_hdr));
    EXPECT_EQ(transport.sent[sizeof(pldm_msg_hdr)],
              PLDM_ACTIVATE_SELF_CONTAINED_COMPONENTS);
    // The request itself reports nothing more
    EXPECT_TRUE(connection->loggingCalls.empty());

    // The device never answers: end the request and the CancelUpdate after it
    expireRequestsUntil(handler, [&result] { return result.has_value(); });
    stdexec::sync_wait(scope.on_empty());
    connection->reset();
}

TEST_F(DeviceUpdaterTest, activationTimeoutReportsOnceForMultipleComponents)
{
    DeviceDiagnosticManager manager(event, reqHandler, instanceIdDb, true);
    auto record = fwDeviceIDRecord;
    std::get<ApplicableComponents>(record) = {0, 1, 2};
    DeviceUpdater updater(eid, packageBytes.data(), packageBytes.size(), record,
                          compImageInfos, compInfo, compIdNameInfo, 512,
                          &manager);
    updater.componentUpdaterMap.emplace(0, std::make_pair(nullptr, false));
    auto& connection =
        utils::RecordingAsioConnectionProvider::getAsioConnection();
    connection->reset();

    updater.reportActivateFirmwareRequestFailure(false, PLDM_ERROR_NOT_READY);
    ASSERT_EQ(connection->loggingCalls.size(), 1U);
    EXPECT_EQ(connection->loggingCalls.front().messageId,
              "NvidiaUpdate.1.4.PLDMCommandResponseTimedOut");
    EXPECT_EQ(connection->loggingCalls.front().additionalData.at(
                  "REDFISH_MESSAGE_ARGS"),
              "ActivateFirmware,NvBMC");
    EXPECT_EQ(manager.legacyCalls, 0U);

    connection->reset();
    updater.reportActivateFirmwareRequestFailure(true, PLDM_ERROR_NOT_READY);
    EXPECT_TRUE(connection->loggingCalls.empty());
    EXPECT_EQ(manager.legacyCalls, 0U);

    // Non-timeout failures retain their existing reporting behavior.
    updater.reportActivateFirmwareRequestFailure(true, PLDM_ERROR);
    EXPECT_TRUE(connection->loggingCalls.empty());
    EXPECT_EQ(manager.legacyCalls, 2U);

    connection->reset();
    updater.componentUpdaterMap.emplace(1, std::make_pair(nullptr, false));
    updater.componentUpdaterMap.emplace(2, std::make_pair(nullptr, false));
    updater.reportActivateFirmwareRequestFailure(false, PLDM_ERROR_NOT_READY);
    EXPECT_TRUE(connection->loggingCalls.empty());
    EXPECT_EQ(manager.legacyCalls, 2U);
    connection->reset();
}
#endif
