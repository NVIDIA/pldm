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

#include "common/test/mocked_utils.hpp"
#include "fw-update/activation.hpp"
#include "fw-update/oem-nvidia/debug_token.hpp"
#include "fw-update/other_device_update_manager.hpp"
#include "fw-update/update_manager.hpp"
#include "requester/test/mock_request.hpp"
#include "test/test_instance_id.hpp"

#include <systemd/sd-bus.h>
#include <systemd/sd-event.h>

#include <sdbusplus/async.hpp>
#include <sdbusplus/exception.hpp>
#include <sdbusplus/test/sdbus_mock.hpp>

#include <algorithm>
#include <cerrno>
#include <sstream>
#include <stdexcept>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

using namespace pldm::fw_update;
using namespace std::chrono;

class DebugTokenInternalTest : public testing::Test
{
  protected:
    DebugTokenInternalTest() :
        busMock(sdbusplus::get_mocked_new(&sdbusMock)),
        event(sdeventplus::Event::get_default()),
        reqHandler(nullptr, event, instanceIdDb, false, seconds(1), 2,
                   milliseconds(100)),
        updateManager(event, reqHandler, instanceIdDb, descriptorMap,
                      componentInfoMap, componentNameMap, true, nullptr)
    {}

    void TearDown() override
    {
        pldm::utils::RecordingAsioConnectionProvider::getAsioConnection()
            ->reset();
    }

    testing::NiceMock<sdbusplus::SdBusMock> sdbusMock;
    TestInstanceIdDb instanceIdDb;
    sdbusplus::bus_t busMock;
    sdeventplus::Event event;
    requester::Handler<requester::Request> reqHandler;
    DescriptorMap descriptorMap;
    ComponentInfoMap componentInfoMap;
    ComponentNameMap componentNameMap;
    UpdateManager updateManager;
};

class RecordingActivation : public Activation
{
  public:
    RecordingActivation(sdbusplus::bus_t& bus, const std::string& objPath,
                        UpdateManager* updateManager) :
        Activation(bus, objPath, software::Activation::Activations::Ready,
                   updateManager)
    {}

    ActivationIntf::Activations activation(Activations value) override
    {
        lastValue = value;
        // Tests need only the plain D-Bus property setter path here.
        // NOLINTNEXTLINE(bugprone-parent-virtual-call)
        return sdbusplus::xyz::openbmc_project::Software::server::Activation::
            activation(value);
    }

    ActivationIntf::Activations lastValue{
        software::Activation::Activations::Ready};
};

static void sealAndRewind(sdbusplus::message::message& msg)
{
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);
}

/** Prepare UpdateManager so DebugToken::startUpdate() can run without a null
 *  deref (otherDeviceUpdateManager, progress timer, and OEM_NVIDIA
 *  debugToken). */
static void wireUpdateManager(UpdateManager& um, sdbusplus::bus_t& bus)
{
    um.otherDeviceUpdateManager = std::make_unique<OtherDeviceUpdateManager>(
        bus, &um, std::vector<sdbusplus::object_path>{});
    um.deviceUpdaterMap.clear();
    um.objPath = "/xyz/openbmc_project/software/debug_token_test";
    um.createProgressUpdateTimer();
#ifdef OEM_NVIDIA
    um.debugToken = std::make_unique<DebugToken>(bus, &um);
#endif
}

TEST_F(DebugTokenInternalTest, isDebugTokenComponentPresentDefaultFalse)
{
    DebugToken debugToken(busMock, &updateManager);

    EXPECT_FALSE(debugToken.isDebugTokenComponentPresent());
}

TEST_F(DebugTokenInternalTest, startTimerReturnsWhenTokenAlreadyCompleted)
{
    DebugToken debugToken(busMock, &updateManager);
    debugToken.tokenPath = "/xyz/openbmc_project/software/Debug_Token_Erase";
    debugToken.tokenVersion = "0.0";
    debugToken.tokenStatus = true;

    debugToken.startTimer(std::chrono::seconds(0));

    sd_event* timerEvent = nullptr;
    ASSERT_EQ(sd_event_default(&timerEvent), 0);
    EXPECT_GE(sd_event_run(timerEvent, 0), 0);
    sd_event_unref(timerEvent);
}

TEST_F(DebugTokenInternalTest, startTimerTimeoutForErasePathTriggersUpdate)
{
    std::vector<sdbusplus::object_path> targets;
    updateManager.otherDeviceUpdateManager =
        std::make_unique<OtherDeviceUpdateManager>(busMock, &updateManager,
                                                   targets);
    updateManager.deviceUpdaterMap.clear();
    updateManager.objPath = "/xyz/openbmc_project/software/debug_token_test";
    updateManager.createProgressUpdateTimer();
    updateManager.debugToken =
        std::make_unique<DebugToken>(busMock, &updateManager);

    DebugToken debugToken(busMock, &updateManager);
    debugToken.tokenPath = "/xyz/openbmc_project/software/Debug_Token_Erase";
    debugToken.tokenVersion = "0.0";
    debugToken.tokenStatus = false;
    debugToken.startTimer(std::chrono::seconds(0));

    sd_event* timerEvent = nullptr;
    ASSERT_EQ(sd_event_default(&timerEvent), 0);
    EXPECT_GE(sd_event_run(timerEvent, 0), 0);
    sd_event_unref(timerEvent);
}

TEST_F(DebugTokenInternalTest, startTimerTimeoutForInstallPathTriggersUpdate)
{
    std::vector<sdbusplus::object_path> targets;
    updateManager.otherDeviceUpdateManager =
        std::make_unique<OtherDeviceUpdateManager>(busMock, &updateManager,
                                                   targets);
    updateManager.deviceUpdaterMap.clear();
    updateManager.objPath = "/xyz/openbmc_project/software/debug_token_test";
    updateManager.createProgressUpdateTimer();
    updateManager.debugToken =
        std::make_unique<DebugToken>(busMock, &updateManager);

    DebugToken debugToken(busMock, &updateManager);
    debugToken.tokenPath = "/xyz/openbmc_project/software/Debug_Token_Install";
    debugToken.tokenVersion = "1.2.3";
    debugToken.tokenStatus = false;
    debugToken.startTimer(std::chrono::seconds(0));

    sd_event* timerEvent = nullptr;
    ASSERT_EQ(sd_event_default(&timerEvent), 0);
    EXPECT_GE(sd_event_run(timerEvent, 0), 0);
    sd_event_unref(timerEvent);
}

TEST_F(DebugTokenInternalTest, startUpdateHandlesFailedNonPldmActivation)
{
    std::vector<sdbusplus::object_path> targets;
    updateManager.otherDeviceUpdateManager =
        std::make_unique<OtherDeviceUpdateManager>(busMock, &updateManager,
                                                   targets);
    updateManager.deviceUpdaterMap.clear();
    updateManager.objPath = "/xyz/openbmc_project/software/debug_token_test";
    updateManager.createProgressUpdateTimer();
    updateManager.debugToken =
        std::make_unique<DebugToken>(busMock, &updateManager);

    EXPECT_NO_THROW({ updateManager.debugToken->startUpdate(); });
}

TEST_F(DebugTokenInternalTest, onActivationChangedMsgActiveSetsTokenStatus)
{
    std::vector<sdbusplus::object_path> targets;
    updateManager.otherDeviceUpdateManager =
        std::make_unique<OtherDeviceUpdateManager>(busMock, &updateManager,
                                                   targets);
    updateManager.deviceUpdaterMap.clear();
    updateManager.objPath = "/xyz/openbmc_project/software/debug_token_active";
    updateManager.createProgressUpdateTimer();
    updateManager.debugToken =
        std::make_unique<DebugToken>(busMock, &updateManager);

    DebugToken debugToken(busMock, &updateManager);
    debugToken.tokenPath = "/xyz/openbmc_project/software/Debug_Token_Install";
    debugToken.tokenStatus = false;

    pldm::dbus::PropertyMap properties;
    properties.emplace(
        "Activation",
        std::string("xyz.openbmc_project.Software.Activation.Activations."
                    "Active"));
    auto rawBus = sdbusplus::bus::new_default();
    auto msg = rawBus.new_method_call("org.test", debugToken.tokenPath.c_str(),
                                      "org.test.Interface", "Method");
    msg.append(std::string(Server::Activation::interface), properties);
    sealAndRewind(msg);

    EXPECT_NO_THROW({ debugToken.onActivationChangedMsg(msg); });
    EXPECT_TRUE(debugToken.tokenStatus);
}

TEST_F(DebugTokenInternalTest, onActivationChangedMsgFailedSetsTokenStatus)
{
    std::vector<sdbusplus::object_path> targets;
    updateManager.otherDeviceUpdateManager =
        std::make_unique<OtherDeviceUpdateManager>(busMock, &updateManager,
                                                   targets);
    updateManager.deviceUpdaterMap.clear();
    updateManager.objPath = "/xyz/openbmc_project/software/debug_token_failed";
    updateManager.createProgressUpdateTimer();
    updateManager.debugToken =
        std::make_unique<DebugToken>(busMock, &updateManager);

    DebugToken debugToken(busMock, &updateManager);
    debugToken.tokenPath = "/xyz/openbmc_project/software/Debug_Token_Install";
    debugToken.tokenStatus = false;

    pldm::dbus::PropertyMap properties;
    properties.emplace(
        "Activation",
        std::string("xyz.openbmc_project.Software.Activation.Activations."
                    "Failed"));
    auto rawBus = sdbusplus::bus::new_default();
    auto msg = rawBus.new_method_call("org.test", debugToken.tokenPath.c_str(),
                                      "org.test.Interface", "Method");
    msg.append(std::string(Server::Activation::interface), properties);
    sealAndRewind(msg);

    EXPECT_NO_THROW({ debugToken.onActivationChangedMsg(msg); });
    EXPECT_TRUE(debugToken.tokenStatus);
}

TEST_F(DebugTokenInternalTest,
       onActivationChangedMsgActivatingKeepsTokenStatusFalse)
{
    DebugToken debugToken(busMock, &updateManager);
    debugToken.tokenPath = "/xyz/openbmc_project/software/Debug_Token_Install";
    debugToken.tokenStatus = false;

    pldm::dbus::PropertyMap properties;
    properties.emplace(
        "Activation",
        std::string("xyz.openbmc_project.Software.Activation.Activations."
                    "Activating"));
    auto rawBus = sdbusplus::bus::new_default();
    auto msg = rawBus.new_method_call("org.test", debugToken.tokenPath.c_str(),
                                      "org.test.Interface", "Method");
    msg.append(std::string(Server::Activation::interface), properties);
    sealAndRewind(msg);

    EXPECT_NO_THROW({ debugToken.onActivationChangedMsg(msg); });
    EXPECT_FALSE(debugToken.tokenStatus);
}

TEST_F(DebugTokenInternalTest,
       onActivationChangedMsgWithoutActivationPropertyKeepsTokenStatusFalse)
{
    DebugToken debugToken(busMock, &updateManager);
    debugToken.tokenPath = "/xyz/openbmc_project/software/Debug_Token_Install";
    debugToken.tokenStatus = false;

    pldm::dbus::PropertyMap properties;
    properties.emplace("Unrelated", std::string("value"));
    auto rawBus = sdbusplus::bus::new_default();
    auto msg = rawBus.new_method_call("org.test", debugToken.tokenPath.c_str(),
                                      "org.test.Interface", "Method");
    msg.append(std::string(Server::Activation::interface), properties);
    sealAndRewind(msg);

    EXPECT_NO_THROW({ debugToken.onActivationChangedMsg(msg); });
    EXPECT_FALSE(debugToken.tokenStatus);
}

TEST_F(DebugTokenInternalTest,
       onActivationChangedMsgDifferentPathKeepsTokenStatusFalse)
{
    DebugToken debugToken(busMock, &updateManager);
    debugToken.tokenPath = "/xyz/openbmc_project/software/Debug_Token_Install";
    debugToken.tokenStatus = false;

    pldm::dbus::PropertyMap properties;
    properties.emplace(
        "Activation",
        std::string("xyz.openbmc_project.Software.Activation.Activations."
                    "Active"));
    auto rawBus = sdbusplus::bus::new_default();
    auto msg = rawBus.new_method_call(
        "org.test", "/xyz/openbmc_project/software/other/not_token",
        "org.test.Interface", "Method");
    msg.append(std::string(Server::Activation::interface), properties);
    sealAndRewind(msg);

    EXPECT_NO_THROW({ debugToken.onActivationChangedMsg(msg); });
    EXPECT_FALSE(debugToken.tokenStatus);
}

TEST_F(DebugTokenInternalTest,
       onActivationChangedMsgIgnoresNonStringActivationProperty)
{
    DebugToken debugToken(busMock, &updateManager);
    debugToken.tokenPath = "/xyz/openbmc_project/software/Debug_Token_Install";
    debugToken.tokenStatus = false;

    pldm::dbus::PropertyMap properties;
    properties.emplace("Activation", true);
    auto rawBus = sdbusplus::bus::new_default();
    auto msg = rawBus.new_method_call("org.test", debugToken.tokenPath.c_str(),
                                      "org.test.Interface", "Method");
    msg.append(std::string(Server::Activation::interface), properties);
    sealAndRewind(msg);

    EXPECT_NO_THROW({ debugToken.onActivationChangedMsg(msg); });
    EXPECT_FALSE(debugToken.tokenStatus);
}

TEST_F(DebugTokenInternalTest,
       startUpdateDoesNotSetActivationWhenNonPldmUpdateIsActivating)
{
    MockdBusHandler dbusHandler;
    EXPECT_CALL(dbusHandler,
                getSubTreePaths(testing::_, testing::_, testing::_))
        .WillRepeatedly(testing::Return(std::vector<std::string>{}));

    std::vector<sdbusplus::object_path> targets;
    updateManager.otherDeviceUpdateManager =
        std::make_unique<OtherDeviceUpdateManager>(busMock, &updateManager,
                                                   targets, dbusHandler);
    updateManager.otherDeviceUpdateManager->uuidMappings.try_emplace(
        "UUID_ACTIVATING");

    updateManager.objPath =
        "/xyz/openbmc_project/software/debug_token_nonpldm_activating";
    auto activation = std::make_unique<RecordingActivation>(
        busMock, updateManager.objPath, &updateManager);
    auto* activationRaw = activation.get();
    updateManager.activation = std::move(activation);

    DebugToken debugToken(busMock, &updateManager);
    EXPECT_NO_THROW({ debugToken.startUpdate(); });
    EXPECT_EQ(activationRaw->lastValue,
              software::Activation::Activations::Ready);
}

namespace
{

const std::string installPath =
    "/xyz/openbmc_project/software/other/Debug_Token_Install";
const std::string erasePath =
    "/xyz/openbmc_project/software/other/Debug_Token_Erase";

/* A package record for a token updater UUID, with one component */
FirmwareDeviceIDRecord tokenRecord(const std::string& uuid,
                                   ApplicableComponents components = {0})
{
    std::vector<uint8_t> bytes;
    for (size_t i = 0; i + 1 < uuid.size(); i += 2)
    {
        bytes.push_back(std::stoi(uuid.substr(i, 2), nullptr, 16));
    }
    return {1, components, "TokenSet", {{PLDM_FWUP_UUID, bytes}}, {}, {}};
}

const ComponentImageInfos tokenImage{
    {10, deadComponent, 0xFFFFFFFF, 0, 0, 16, 32, "1.2"}};

} // namespace

TEST_F(DebugTokenInternalTest, startTokenUpdateInstallsTheTokenOfThePackage)
{
    wireUpdateManager(updateManager, busMock);
    auto& connection =
        pldm::utils::RecordingAsioConnectionProvider::getAsioConnection();
    connection->reset();
    OtherDeviceUpdateManager otherDevices(busMock, &updateManager, {});
    otherDevices.otherDeviceDescriptorMap[{InstallTokenUUID, ""}] = {
        "svc", installPath};
    otherDevices.otherDeviceDescriptorMap[{EraseTokenUUID, ""}] = {
        "svc", erasePath};

    DebugToken debugToken(busMock, &updateManager);
    debugToken.startTokenUpdate({tokenRecord(InstallTokenUUID)}, tokenImage, -1,
                                otherDevices);

    EXPECT_TRUE(debugToken.isDebugTokenComponentPresent());
    EXPECT_EQ(debugToken.tokenPath, installPath);
    EXPECT_EQ(debugToken.tokenVersion, "1.2");
    // StartUpdate on the install object, with its five arguments
    ASSERT_EQ(connection->unmatchedCalls.size(), 1u);
    EXPECT_EQ(connection->unmatchedCalls[0].argumentCount, 9u);
    EXPECT_EQ(debugToken.activationMatches.size(), 1u);
    EXPECT_NE(debugToken.timer, nullptr);
    EXPECT_FALSE(debugToken.tokenStatus);
}

TEST_F(DebugTokenInternalTest, startTokenUpdateErasesWithoutAnInstallRecord)
{
    wireUpdateManager(updateManager, busMock);
    auto& connection =
        pldm::utils::RecordingAsioConnectionProvider::getAsioConnection();
    connection->reset();
    OtherDeviceUpdateManager otherDevices(busMock, &updateManager, {});
    otherDevices.otherDeviceDescriptorMap[{EraseTokenUUID, ""}] = {
        "svc", erasePath};

    // Records that carry no install token: another UUID, a component that is
    // not the token, and no applicable component
    FirmwareDeviceIDRecords records{tokenRecord(EraseTokenUUID),
                                    tokenRecord(InstallTokenUUID, {1}),
                                    tokenRecord(InstallTokenUUID, {})};
    ComponentImageInfos images{tokenImage[0],
                               {10, 100, 0xFFFFFFFF, 0, 0, 0, 4, "2.0"}};
    DebugToken debugToken(busMock, &updateManager);
    debugToken.startTokenUpdate(records, images, -1, otherDevices);

    EXPECT_FALSE(debugToken.isDebugTokenComponentPresent());
    EXPECT_EQ(debugToken.tokenPath, erasePath);
    ASSERT_EQ(connection->unmatchedCalls.size(), 1u);
    EXPECT_EQ(connection->unmatchedCalls[0].argumentCount, 9u);
    EXPECT_NE(debugToken.timer, nullptr);
}

TEST_F(DebugTokenInternalTest, startTokenUpdateDoesNotEraseAnUnresolvedInstall)
{
    wireUpdateManager(updateManager, busMock);
    OtherDeviceUpdateManager otherDevices(busMock, &updateManager, {});
    otherDevices.otherDeviceDescriptorMap[{EraseTokenUUID, ""}] = {
        "svc", erasePath};

    DebugToken debugToken(busMock, &updateManager);
    debugToken.startTokenUpdate({tokenRecord(InstallTokenUUID)}, tokenImage, -1,
                                otherDevices);

    EXPECT_FALSE(debugToken.isDebugTokenComponentPresent());
    EXPECT_TRUE(debugToken.tokenPath.empty());
    EXPECT_TRUE(debugToken.activationMatches.empty());
    EXPECT_EQ(debugToken.timer, nullptr);
}

TEST_F(DebugTokenInternalTest, startTokenUpdateReportsAMissingEraseObject)
{
    wireUpdateManager(updateManager, busMock);
    auto& connection =
        pldm::utils::RecordingAsioConnectionProvider::getAsioConnection();
    connection->reset();
    OtherDeviceUpdateManager otherDevices(busMock, &updateManager, {});

    DebugToken debugToken(busMock, &updateManager);
    debugToken.startTokenUpdate({}, {}, -1, otherDevices);

    EXPECT_TRUE(debugToken.tokenPath.empty());
    EXPECT_EQ(debugToken.timer, nullptr);
    EXPECT_TRUE(
        std::any_of(connection->loggingCalls.begin(),
                    connection->loggingCalls.end(), [](const auto& call) {
                        return call.messageId == debugTokenEraseFailed;
                    }));
}

TEST_F(DebugTokenInternalTest, startTokenUpdateFailedStartUpdateEndsTheToken)
{
    wireUpdateManager(updateManager, busMock);
    auto& connection =
        pldm::utils::RecordingAsioConnectionProvider::getAsioConnection();
    connection->reset();
    connection->nextError =
        boost::system::errc::make_error_code(boost::system::errc::io_error);
    OtherDeviceUpdateManager otherDevices(busMock, &updateManager, {});
    otherDevices.otherDeviceDescriptorMap[{EraseTokenUUID, ""}] = {
        "svc", erasePath};

    DebugToken debugToken(busMock, &updateManager);
    debugToken.startTokenUpdate({}, {}, -1, otherDevices);
    connection->nextError.clear();

    EXPECT_TRUE(debugToken.tokenStatus);
    EXPECT_TRUE(debugToken.activationMatches.empty());
    // A refused call is not reported as a timeout
    auto call = std::find_if(
        connection->loggingCalls.begin(), connection->loggingCalls.end(),
        [](const auto& c) { return c.messageId == debugTokenEraseFailed; });
    ASSERT_NE(call, connection->loggingCalls.end());
    EXPECT_EQ(call->additionalData.at("REDFISH_MESSAGE_ARGS"),
              "Debug_Token_Erase,Debug token service is not ready.");
}
