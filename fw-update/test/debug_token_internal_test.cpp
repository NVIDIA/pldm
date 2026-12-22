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
#include "fw-update/dbusutil.hpp"
#include "fw-update/device_updater.hpp"
#include "fw-update/oem-nvidia/debug_token.hpp"
#include "fw-update/other_device_update_manager.hpp"
#include "fw-update/update_manager.hpp"
#include "requester/test/mock_request.hpp"
#include "test/test_instance_id.hpp"

#include <systemd/sd-bus.h>
#include <systemd/sd-event.h>

#include <sdbusplus/exception.hpp>
#include <sdbusplus/test/sdbus_mock.hpp>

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

    testing::NiceMock<sdbusplus::SdBusMock> sdbusMock;
    TestInstanceIdDb instanceIdDb;
    sdbusplus::bus::bus busMock;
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

TEST_F(DebugTokenInternalTest, activateReturnsFalseWhenDbusSetPropertyFails)
{
    DebugToken debugToken(busMock, &updateManager);
    debugToken.tokenPath =
        "/xyz/openbmc_project/software/Debug_Token_Erase";

    auto status = debugToken.activate();

    EXPECT_FALSE(status);
}

TEST_F(DebugTokenInternalTest, getFilePathReturnsEmptyWhenNoMatchingUuid)
{
    DebugToken debugToken(busMock, &updateManager);

    auto [directoryPath, objectPath] = debugToken.getFilePath(InstallTokenUUID);

    EXPECT_TRUE(directoryPath.empty());
    EXPECT_TRUE(objectPath.empty());
}

TEST_F(DebugTokenInternalTest, setVersionHandlesDbusFailure)
{
    DebugToken debugToken(busMock, &updateManager);
    debugToken.tokenPath = "/xyz/openbmc_project/software/nonexistent";
    debugToken.tokenVersion = "1.0";

    EXPECT_NO_THROW({ debugToken.setVersion(); });
}

TEST_F(DebugTokenInternalTest,
       onActivationChangedMsgIgnoresSignalForDifferentObjectPath)
{
    DebugToken debugToken(busMock, &updateManager);
    debugToken.tokenPath = "/xyz/openbmc_project/software/Debug_Token_Install";
    debugToken.tokenStatus = false;

    pldm::dbus::PropertyMap properties;
    properties.emplace("Activation",
                       std::string("xyz.openbmc_project.Software.Activation."
                                   "Activations.Active"));

    auto msg = busMock.new_method_call(
        "xyz.openbmc_project.TestService",
        "/xyz/openbmc_project/software/some_other_component",
        "xyz.openbmc_project.TestInterface", "TestMethod");
    msg.append(std::string(Server::Activation::interface), properties);

    EXPECT_THROW({ debugToken.onActivationChangedMsg(msg); }, std::logic_error);
    EXPECT_FALSE(debugToken.tokenStatus);
}

TEST_F(DebugTokenInternalTest, isDebugTokenComponentPresentDefaultFalse)
{
    DebugToken debugToken(busMock, &updateManager);

    EXPECT_FALSE(debugToken.isDebugTokenComponentPresent());
}

TEST_F(DebugTokenInternalTest, startTimerReturnsWhenTokenAlreadyCompleted)
{
    DebugToken debugToken(busMock, &updateManager);
    debugToken.tokenPath =
        "/xyz/openbmc_project/software/Debug_Token_Erase";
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
    std::vector<sdbusplus::message::object_path> targets;
    updateManager.otherDeviceUpdateManager =
        std::make_unique<OtherDeviceUpdateManager>(busMock, &updateManager,
                                                   targets);
    updateManager.deviceUpdaterMap.clear();
    updateManager.objPath = "/xyz/openbmc_project/software/debug_token_test";
    updateManager.createProgressUpdateTimer();
    updateManager.debugToken =
        std::make_unique<DebugToken>(busMock, &updateManager);

    DebugToken debugToken(busMock, &updateManager);
    debugToken.tokenPath =
        "/xyz/openbmc_project/software/Debug_Token_Erase";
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
    std::vector<sdbusplus::message::object_path> targets;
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

TEST_F(DebugTokenInternalTest, updateDebugTokenEraseReportsFailureWhenPathEmpty)
{
    DebugToken debugToken(busMock, &updateManager);
    std::vector<sdbusplus::message::object_path> targets;
    updateManager.otherDeviceUpdateManager =
        std::make_unique<OtherDeviceUpdateManager>(busMock, &updateManager,
                                                   targets);
    updateManager.deviceUpdaterMap.clear();
    updateManager.objPath = "/xyz/openbmc_project/software/debug_token_test";
    updateManager.createProgressUpdateTimer();
    updateManager.debugToken =
        std::make_unique<DebugToken>(busMock, &updateManager);

    FirmwareDeviceIDRecords fwDeviceIDRecords;
    ComponentImageInfos componentImageInfos;
    std::istringstream package("dummy package");

    // With no install-token record the erase-token branch runs, and
    // getFilePath(EraseTokenUUID) resolves to an empty object path. The branch
    // logs the erase failure and returns before assigning the token version,
    // so tokenVersion stays empty instead of being set to "0.0".
    EXPECT_NO_THROW({
        debugToken.updateDebugToken(fwDeviceIDRecords, componentImageInfos,
                                    package);
    });
    EXPECT_FALSE(debugToken.isDebugTokenComponentPresent());
    EXPECT_TRUE(debugToken.tokenVersion.empty());
}

TEST_F(DebugTokenInternalTest, startUpdateHandlesFailedNonPldmActivation)
{
    std::vector<sdbusplus::message::object_path> targets;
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

TEST_F(DebugTokenInternalTest,
       activateReturnsFalseWhenDbusSetPropertyFailsForInstallToken)
{
    DebugToken debugToken(busMock, &updateManager);
    debugToken.tokenPath = "/xyz/openbmc_project/software/Debug_Token_Install";
    debugToken.tokenVersion = "1.2.3";

    auto status = debugToken.activate();
    EXPECT_FALSE(status);
}

TEST_F(DebugTokenInternalTest, onActivationChangedMsgActiveSetsTokenStatus)
{
    std::vector<sdbusplus::message::object_path> targets;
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
    std::vector<sdbusplus::message::object_path> targets;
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
       updateDebugTokenInstallUuidWithEmptyApplicableComponents)
{
    std::vector<sdbusplus::message::object_path> targets;
    updateManager.otherDeviceUpdateManager =
        std::make_unique<OtherDeviceUpdateManager>(busMock, &updateManager,
                                                   targets);
    updateManager.deviceUpdaterMap.clear();
    updateManager.objPath = "/xyz/openbmc_project/software/debug_token_empty";
    updateManager.createProgressUpdateTimer();
    updateManager.debugToken =
        std::make_unique<DebugToken>(busMock, &updateManager);

    DebugToken debugToken(busMock, &updateManager);
    FirmwareDeviceIDRecords fwDeviceIDRecords{
        {1,
         {},
         "VersionString",
         {{PLDM_FWUP_UUID,
           std::vector<uint8_t>{0x76, 0x91, 0x0D, 0xFA, 0x1E, 0x4C, 0x11, 0xED,
                                0x86, 0x1D, 0x02, 0x42, 0xAC, 0x12, 0x00,
                                0x02}}},
         {}}};
    ComponentImageInfos componentImageInfos;
    std::istringstream package("dummy package");

    EXPECT_NO_THROW({
        debugToken.updateDebugToken(fwDeviceIDRecords, componentImageInfos,
                                    package);
    });
    EXPECT_FALSE(debugToken.isDebugTokenComponentPresent());
}

TEST_F(DebugTokenInternalTest, updateDebugTokenSkipsNonMatchingUuid)
{
    std::vector<sdbusplus::message::object_path> targets;
    updateManager.otherDeviceUpdateManager =
        std::make_unique<OtherDeviceUpdateManager>(busMock, &updateManager,
                                                   targets);
    updateManager.deviceUpdaterMap.clear();
    updateManager.objPath = "/xyz/openbmc_project/software/debug_token_nomatch";
    updateManager.createProgressUpdateTimer();
    updateManager.debugToken =
        std::make_unique<DebugToken>(busMock, &updateManager);

    DebugToken debugToken(busMock, &updateManager);
    FirmwareDeviceIDRecords fwDeviceIDRecords{
        {1,
         {0},
         "VersionString",
         {{PLDM_FWUP_UUID,
           std::vector<uint8_t>{0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                0x00}}},
         {}}};
    ComponentImageInfos componentImageInfos{
        {10, deadComponent, 0xFFFFFFFF, 0, 0, 0, 4, "VersionString2"}};
    std::istringstream package("12345678");

    EXPECT_NO_THROW({
        debugToken.updateDebugToken(fwDeviceIDRecords, componentImageInfos,
                                    package);
    });
    EXPECT_FALSE(debugToken.isDebugTokenComponentPresent());
}

TEST_F(DebugTokenInternalTest, updateDebugTokenSkipsNonDeadInstallComponent)
{
    std::vector<sdbusplus::message::object_path> targets;
    updateManager.otherDeviceUpdateManager =
        std::make_unique<OtherDeviceUpdateManager>(busMock, &updateManager,
                                                   targets);
    updateManager.deviceUpdaterMap.clear();
    updateManager.objPath =
        "/xyz/openbmc_project/software/debug_token_non_dead_comp";
    updateManager.createProgressUpdateTimer();
    updateManager.debugToken =
        std::make_unique<DebugToken>(busMock, &updateManager);

    DebugToken debugToken(busMock, &updateManager);
    FirmwareDeviceIDRecords fwDeviceIDRecords{
        {1,
         {0},
         "VersionString",
         {{PLDM_FWUP_UUID,
           std::vector<uint8_t>{0x76, 0x91, 0x0D, 0xFA, 0x1E, 0x4C, 0x11, 0xED,
                                0x86, 0x1D, 0x02, 0x42, 0xAC, 0x12, 0x00,
                                0x02}}},
         {}}};
    ComponentImageInfos componentImageInfos{
        {10, 100, 0xFFFFFFFF, 0, 0, 0, 4, "VersionString2"}};
    std::istringstream package("12345678");

    EXPECT_NO_THROW({
        debugToken.updateDebugToken(fwDeviceIDRecords, componentImageInfos,
                                    package);
    });
    EXPECT_FALSE(debugToken.isDebugTokenComponentPresent());
}

TEST_F(DebugTokenInternalTest,
       updateDebugTokenInstallUuidDeadComponentWithMissingPath)
{
    std::vector<sdbusplus::message::object_path> targets;
    updateManager.otherDeviceUpdateManager =
        std::make_unique<OtherDeviceUpdateManager>(busMock, &updateManager,
                                                   targets);
    updateManager.deviceUpdaterMap.clear();
    updateManager.objPath =
        "/xyz/openbmc_project/software/debug_token_dead_component";
    updateManager.createProgressUpdateTimer();
    updateManager.debugToken =
        std::make_unique<DebugToken>(busMock, &updateManager);

    DebugToken debugToken(busMock, &updateManager);
    FirmwareDeviceIDRecords fwDeviceIDRecords{
        {1,
         {0},
         "VersionString",
         {{PLDM_FWUP_UUID,
           std::vector<uint8_t>{0x76, 0x91, 0x0D, 0xFA, 0x1E, 0x4C, 0x11, 0xED,
                                0x86, 0x1D, 0x02, 0x42, 0xAC, 0x12, 0x00,
                                0x02}}},
         {}}};
    ComponentImageInfos componentImageInfos{
        {10, deadComponent, 0xFFFFFFFF, 0, 0, 0, 4, "VersionString3"}};
    std::istringstream package("ABCDEFGH");

    EXPECT_NO_THROW({
        debugToken.updateDebugToken(fwDeviceIDRecords, componentImageInfos,
                                    package);
    });
    EXPECT_FALSE(debugToken.isDebugTokenComponentPresent());
}

TEST_F(DebugTokenInternalTest, activateReturnsTrueWhenDbusSetPropertySucceeds)
{
    MockdBusHandler dbusHandler;
    DebugToken debugToken(busMock, &updateManager, dbusHandler);
    debugToken.tokenPath = "/xyz/openbmc_project/software/Debug_Token_Install";

    EXPECT_CALL(dbusHandler, setDbusProperty(testing::_, testing::_)).Times(1);
    EXPECT_TRUE(debugToken.activate());
}

TEST_F(DebugTokenInternalTest, setVersionUsesDbusPropertyWhenAvailable)
{
    MockdBusHandler dbusHandler;
    DebugToken debugToken(busMock, &updateManager, dbusHandler);
    debugToken.tokenPath = "/xyz/openbmc_project/software/Debug_Token_Install";
    debugToken.tokenVersion = "9.9.9";

    EXPECT_CALL(dbusHandler, setDbusProperty(testing::_, testing::_)).Times(1);
    EXPECT_NO_THROW({ debugToken.setVersion(); });
}

TEST_F(DebugTokenInternalTest, getFilePathReturnsDirectoryForMatchingUuid)
{
    MockdBusHandler dbusHandler;
    DebugToken debugToken(busMock, &updateManager, dbusHandler);

    EXPECT_CALL(dbusHandler,
                getSubTreePaths(testing::_, testing::_, testing::_))
        .WillOnce(testing::Return(
            std::vector<std::string>{"/xyz/openbmc_project/software/other/a"}));
    EXPECT_CALL(dbusHandler,
                getDbusPropertyVariant(testing::_, testing::_, testing::_))
        .WillRepeatedly([](const char* objPath, const char* property,
                           const char*) -> pldm::utils::PropertyValue {
            if (std::string(objPath) ==
                    "/xyz/openbmc_project/software/other/a" &&
                std::string(property) == "UUID")
            {
                return std::string(InstallTokenUUID);
            }
            if (std::string(objPath) ==
                    "/xyz/openbmc_project/software/other/a" &&
                std::string(property) == "Path")
            {
                return std::string("/tmp/debug-token/a/token.bin");
            }
            throw std::runtime_error("unexpected property request");
        });

    auto [directoryPath, objectPath] = debugToken.getFilePath(InstallTokenUUID);
    EXPECT_EQ(directoryPath, "/tmp/debug-token/a");
    EXPECT_EQ(objectPath, "/xyz/openbmc_project/software/other/a");
}

TEST_F(DebugTokenInternalTest, getFilePathSkipsEntryWhenPathLookupThrows)
{
    MockdBusHandler dbusHandler;
    DebugToken debugToken(busMock, &updateManager, dbusHandler);

    EXPECT_CALL(dbusHandler,
                getSubTreePaths(testing::_, testing::_, testing::_))
        .WillOnce(testing::Return(
            std::vector<std::string>{"/xyz/openbmc_project/software/other/a",
                                     "/xyz/openbmc_project/software/other/b"}));
    EXPECT_CALL(dbusHandler,
                getDbusPropertyVariant(testing::_, testing::_, testing::_))
        .WillRepeatedly([](const char* objPath, const char* property,
                           const char*) -> pldm::utils::PropertyValue {
            if (std::string(property) == "UUID")
            {
                return std::string(InstallTokenUUID);
            }
            if (std::string(property) == "Path")
            {
                if (std::string(objPath) ==
                    "/xyz/openbmc_project/software/other/a")
                {
                    throw std::runtime_error("path missing");
                }
                if (std::string(objPath) ==
                    "/xyz/openbmc_project/software/other/b")
                {
                    return std::string("/tmp/debug-token/b/token.bin");
                }
            }
            throw std::runtime_error("unexpected property request");
        });

    auto [directoryPath, objectPath] = debugToken.getFilePath(InstallTokenUUID);
    EXPECT_EQ(directoryPath, "/tmp/debug-token/b");
    EXPECT_EQ(objectPath, "/xyz/openbmc_project/software/other/b");
}

TEST_F(DebugTokenInternalTest, getFilePathReturnsEmptyOnUuidReadFailure)
{
    // A D-Bus failure while reading the UUID property is logged and the entry
    // skipped, so getFilePath returns an empty path. The caller
    // (updateDebugToken) then reports the failure via its empty-path check.
    MockdBusHandler dbusHandler;
    DebugToken debugToken(busMock, &updateManager, dbusHandler);

    EXPECT_CALL(dbusHandler,
                getSubTreePaths(testing::_, testing::_, testing::_))
        .WillOnce(testing::Return(
            std::vector<std::string>{"/xyz/openbmc_project/software/other/a"}));
    EXPECT_CALL(dbusHandler,
                getDbusPropertyVariant(testing::_, testing::_, testing::_))
        .WillRepeatedly([](const char*, const char*,
                           const char*) -> pldm::utils::PropertyValue {
            throw sdbusplus::exception::SdBusError(EIO,
                                                   "mock UUID read failure");
        });

    auto [directoryPath, objectPath] = debugToken.getFilePath(InstallTokenUUID);
    EXPECT_TRUE(directoryPath.empty());
    EXPECT_TRUE(objectPath.empty());
}

TEST_F(DebugTokenInternalTest, getFilePathReturnsEmptyOnPathReadFailure)
{
    // A D-Bus failure while reading the Path property (after the UUID matched)
    // is likewise logged and the entry skipped, so getFilePath returns an
    // empty path for the caller to handle.
    MockdBusHandler dbusHandler;
    DebugToken debugToken(busMock, &updateManager, dbusHandler);

    EXPECT_CALL(dbusHandler,
                getSubTreePaths(testing::_, testing::_, testing::_))
        .WillOnce(testing::Return(
            std::vector<std::string>{"/xyz/openbmc_project/software/other/a"}));
    EXPECT_CALL(dbusHandler,
                getDbusPropertyVariant(testing::_, testing::_, testing::_))
        .WillRepeatedly([](const char*, const char* property,
                           const char*) -> pldm::utils::PropertyValue {
            if (std::string(property) == "UUID")
            {
                return std::string(InstallTokenUUID);
            }
            throw sdbusplus::exception::SdBusError(EIO,
                                                   "mock Path read failure");
        });

    auto [directoryPath, objectPath] = debugToken.getFilePath(InstallTokenUUID);
    EXPECT_TRUE(directoryPath.empty());
    EXPECT_TRUE(objectPath.empty());
}

TEST_F(DebugTokenInternalTest,
       updateDebugTokenDoesNotEraseWhenInstallUnresolved)
{
    // A package carrying an install token whose D-Bus object cannot be
    // resolved must not fall through to the erase branch, which would erase a
    // token when the caller asked to install one. getFilePath() is therefore
    // called exactly once, for the install UUID, and never again for the
    // erase UUID -- a second call would mean the erase lookup ran.
    std::vector<sdbusplus::message::object_path> targets;
    updateManager.otherDeviceUpdateManager =
        std::make_unique<OtherDeviceUpdateManager>(busMock, &updateManager,
                                                   targets);
    updateManager.deviceUpdaterMap.clear();
    updateManager.objPath =
        "/xyz/openbmc_project/software/debug_token_install_unresolved";
    updateManager.createProgressUpdateTimer();
    updateManager.debugToken =
        std::make_unique<DebugToken>(busMock, &updateManager);

    MockdBusHandler dbusHandler;
    DebugToken debugToken(busMock, &updateManager, dbusHandler);

    EXPECT_CALL(dbusHandler,
                getSubTreePaths(testing::_, testing::_, testing::_))
        .Times(1)
        .WillOnce(testing::Return(std::vector<std::string>{}));

    FirmwareDeviceIDRecords fwDeviceIDRecords{
        {1,
         {0},
         "VersionString",
         {{PLDM_FWUP_UUID,
           std::vector<uint8_t>{0x76, 0x91, 0x0D, 0xFA, 0x1E, 0x4C, 0x11, 0xED,
                                0x86, 0x1D, 0x02, 0x42, 0xAC, 0x12, 0x00,
                                0x02}}},
         {}}};
    ComponentImageInfos componentImageInfos{
        {10, deadComponent, 0xFFFFFFFF, 0, 0, 0, 4, "VersionString2"}};
    std::istringstream package("12345678");

    EXPECT_NO_THROW({
        debugToken.updateDebugToken(fwDeviceIDRecords, componentImageInfos,
                                    package);
    });
    EXPECT_FALSE(debugToken.isDebugTokenComponentPresent());
    EXPECT_TRUE(debugToken.tokenVersion.empty());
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

TEST_F(DebugTokenInternalTest, getFilePathHandlesEmptyUuidAndEmptyPath)
{
    MockdBusHandler dbusHandler;
    DebugToken debugToken(busMock, &updateManager, dbusHandler);

    EXPECT_CALL(dbusHandler,
                getSubTreePaths(testing::_, testing::_, testing::_))
        .WillOnce(testing::Return(
            std::vector<std::string>{"/xyz/openbmc_project/software/other/a",
                                     "/xyz/openbmc_project/software/other/b"}));
    EXPECT_CALL(dbusHandler,
                getDbusPropertyVariant(testing::_, testing::_, testing::_))
        .WillRepeatedly([](const char* objPath, const char* property,
                           const char*) -> pldm::utils::PropertyValue {
            if (std::string(objPath) ==
                    "/xyz/openbmc_project/software/other/a" &&
                std::string(property) == "UUID")
            {
                return std::string("");
            }
            if (std::string(objPath) ==
                    "/xyz/openbmc_project/software/other/b" &&
                std::string(property) == "UUID")
            {
                return std::string(InstallTokenUUID);
            }
            if (std::string(objPath) ==
                    "/xyz/openbmc_project/software/other/b" &&
                std::string(property) == "Path")
            {
                return std::string("");
            }
            throw std::runtime_error("unexpected property request");
        });

    auto [directoryPath, objectPath] = debugToken.getFilePath(InstallTokenUUID);
    EXPECT_TRUE(directoryPath.empty());
    EXPECT_TRUE(objectPath.empty());
}

TEST_F(DebugTokenInternalTest, updateDebugTokenInstallPathSetsTokenPresent)
{
    MockdBusHandler dbusHandler;
    DebugToken debugToken(busMock, &updateManager, dbusHandler);

    EXPECT_CALL(dbusHandler,
                getSubTreePaths(testing::_, testing::_, testing::_))
        .WillRepeatedly(testing::Return(std::vector<std::string>{
            "/xyz/openbmc_project/software/other/install"}));
    EXPECT_CALL(dbusHandler,
                getDbusPropertyVariant(testing::_, testing::_, testing::_))
        .WillRepeatedly([](const char* objPath, const char* property,
                           const char*) -> pldm::utils::PropertyValue {
            if (std::string(objPath) ==
                    "/xyz/openbmc_project/software/other/install" &&
                std::string(property) == "UUID")
            {
                return std::string(InstallTokenUUID);
            }
            if (std::string(objPath) ==
                    "/xyz/openbmc_project/software/other/install" &&
                std::string(property) == "Path")
            {
                return std::string("/tmp/debug-token/install/token.bin");
            }
            throw std::runtime_error("unexpected property request");
        });
    // Install defers both writes to onTokenInterfaceAdded().
    EXPECT_CALL(dbusHandler, setDbusProperty(testing::_, testing::_)).Times(0);

    FirmwareDeviceIDRecords fwDeviceIDRecords{
        {1,
         {0},
         "VersionString",
         {{PLDM_FWUP_UUID,
           std::vector<uint8_t>{0x76, 0x91, 0x0D, 0xFA, 0x1E, 0x4C, 0x11, 0xED,
                                0x86, 0x1D, 0x02, 0x42, 0xAC, 0x12, 0x00,
                                0x02}}},
         {0}}};
    ComponentImageInfos componentImageInfos{
        {10, deadComponent, 0xFFFFFFFF, 0, 0, 0, 4, "VersionStringInstall"}};
    std::istringstream package("ABCD");

    EXPECT_NO_THROW({
        debugToken.updateDebugToken(fwDeviceIDRecords, componentImageInfos,
                                    package);
    });
    EXPECT_TRUE(debugToken.isDebugTokenComponentPresent());
    EXPECT_EQ(debugToken.tokenPath,
              "/xyz/openbmc_project/software/other/install");
}

TEST_F(DebugTokenInternalTest,
       updateDebugTokenHandlesNonUuidDescriptorThenInstallsToken)
{
    MockdBusHandler dbusHandler;
    DebugToken debugToken(busMock, &updateManager, dbusHandler);

    EXPECT_CALL(dbusHandler,
                getSubTreePaths(testing::_, testing::_, testing::_))
        .WillRepeatedly(testing::Return(std::vector<std::string>{
            "/xyz/openbmc_project/software/other/install2"}));
    EXPECT_CALL(dbusHandler,
                getDbusPropertyVariant(testing::_, testing::_, testing::_))
        .WillRepeatedly([](const char* objPath, const char* property,
                           const char*) -> pldm::utils::PropertyValue {
            if (std::string(objPath) ==
                    "/xyz/openbmc_project/software/other/install2" &&
                std::string(property) == "UUID")
            {
                return std::string(InstallTokenUUID);
            }
            if (std::string(objPath) ==
                    "/xyz/openbmc_project/software/other/install2" &&
                std::string(property) == "Path")
            {
                return std::string("/tmp/debug-token/install2/token.bin");
            }
            throw std::runtime_error("unexpected property request");
        });
    // Install defers both writes to onTokenInterfaceAdded().
    EXPECT_CALL(dbusHandler, setDbusProperty(testing::_, testing::_)).Times(0);

    FirmwareDeviceIDRecords fwDeviceIDRecords{
        {1,
         {0},
         "VersionString",
         {{PLDM_FWUP_VENDOR_DEFINED,
           std::make_tuple("APSKU",
                           std::vector<uint8_t>{0x01, 0x02, 0x03, 0x04})},
          {PLDM_FWUP_UUID,
           std::vector<uint8_t>{0x76, 0x91, 0x0D, 0xFA, 0x1E, 0x4C, 0x11, 0xED,
                                0x86, 0x1D, 0x02, 0x42, 0xAC, 0x12, 0x00,
                                0x02}}},
         {0}}};
    ComponentImageInfos componentImageInfos{
        {10, deadComponent, 0xFFFFFFFF, 0, 0, 0, 4, "VersionStringInstall2"}};
    std::istringstream package("WXYZ");

    EXPECT_NO_THROW({
        debugToken.updateDebugToken(fwDeviceIDRecords, componentImageInfos,
                                    package);
    });
    EXPECT_TRUE(debugToken.isDebugTokenComponentPresent());
    EXPECT_EQ(debugToken.tokenPath,
              "/xyz/openbmc_project/software/other/install2");
}

TEST_F(DebugTokenInternalTest,
       getFilePathReturnsEmptyWhenUuidDoesNotMatchRequestedUuid)
{
    MockdBusHandler dbusHandler;
    DebugToken debugToken(busMock, &updateManager, dbusHandler);

    EXPECT_CALL(dbusHandler,
                getSubTreePaths(testing::_, testing::_, testing::_))
        .WillOnce(testing::Return(
            std::vector<std::string>{"/xyz/openbmc_project/software/other/a"}));
    EXPECT_CALL(dbusHandler,
                getDbusPropertyVariant(testing::_, testing::_, testing::_))
        .WillOnce(
            testing::Return(std::string("00112233445566778899AABBCCDDEEFF")));

    auto [directoryPath, objectPath] = debugToken.getFilePath(InstallTokenUUID);
    EXPECT_TRUE(directoryPath.empty());
    EXPECT_TRUE(objectPath.empty());
}

TEST_F(DebugTokenInternalTest, getFilePathContinuesWhenUuidLookupThrows)
{
    MockdBusHandler dbusHandler;
    DebugToken debugToken(busMock, &updateManager, dbusHandler);

    EXPECT_CALL(dbusHandler,
                getSubTreePaths(testing::_, testing::_, testing::_))
        .WillOnce(testing::Return(
            std::vector<std::string>{"/xyz/openbmc_project/software/other/a",
                                     "/xyz/openbmc_project/software/other/b"}));
    EXPECT_CALL(dbusHandler,
                getDbusPropertyVariant(testing::_, testing::_, testing::_))
        .WillRepeatedly([](const char* objPath, const char* property,
                           const char*) -> pldm::utils::PropertyValue {
            if (std::string(objPath) ==
                    "/xyz/openbmc_project/software/other/a" &&
                std::string(property) == "UUID")
            {
                throw std::runtime_error("uuid read failed");
            }
            if (std::string(objPath) ==
                    "/xyz/openbmc_project/software/other/b" &&
                std::string(property) == "UUID")
            {
                return std::string(InstallTokenUUID);
            }
            if (std::string(objPath) ==
                    "/xyz/openbmc_project/software/other/b" &&
                std::string(property) == "Path")
            {
                return std::string("/tmp/debug-token/b/token.bin");
            }
            throw std::runtime_error("unexpected property request");
        });

    auto [directoryPath, objectPath] = debugToken.getFilePath(InstallTokenUUID);
    EXPECT_EQ(directoryPath, "/tmp/debug-token/b");
    EXPECT_EQ(objectPath, "/xyz/openbmc_project/software/other/b");
}

TEST_F(DebugTokenInternalTest, getValidPathsHandlesSubTreeQueryException)
{
    MockdBusHandler dbusHandler;
    DebugToken debugToken(busMock, &updateManager, dbusHandler);

    EXPECT_CALL(dbusHandler,
                getSubTreePaths(testing::_, testing::_, testing::_))
        .WillOnce(testing::Throw(std::runtime_error("mapper failure")));

    std::vector<std::string> paths;
    EXPECT_NO_THROW({ debugToken.getValidPaths(paths); });
    EXPECT_TRUE(paths.empty());
}

TEST_F(DebugTokenInternalTest,
       onActivationChangedMsgThrowsForNonStringActivationProperty)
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

    EXPECT_THROW(
        { debugToken.onActivationChangedMsg(msg); }, std::bad_variant_access);
    EXPECT_FALSE(debugToken.tokenStatus);
}

TEST_F(DebugTokenInternalTest,
       startUpdateDoesNotSetActivationWhenNonPldmUpdateIsActivating)
{
    MockdBusHandler dbusHandler;
    EXPECT_CALL(dbusHandler,
                getSubTreePaths(testing::_, testing::_, testing::_))
        .WillRepeatedly(testing::Return(std::vector<std::string>{}));

    std::vector<sdbusplus::message::object_path> targets;
    updateManager.otherDeviceUpdateManager =
        std::make_unique<OtherDeviceUpdateManager>(busMock, &updateManager,
                                                   targets, dbusHandler);
    updateManager.otherDeviceUpdateManager->uuidMappings["UUID_ACTIVATING"] = {
        "1.0", "CompActivating"};
    updateManager.otherDeviceUpdateManager
        ->isImageFileProcessed["UUID_ACTIVATING"] = true;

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

TEST_F(DebugTokenInternalTest,
       updateDebugTokenSkipsUuidDescriptorWithEmptyPayload)
{
    // The erase branch now reports the failure and calls startUpdate() to let
    // the rest of the update continue, so the UpdateManager state it touches
    // has to exist.
    std::vector<sdbusplus::message::object_path> targets;
    updateManager.otherDeviceUpdateManager =
        std::make_unique<OtherDeviceUpdateManager>(busMock, &updateManager,
                                                   targets);
    updateManager.deviceUpdaterMap.clear();
    updateManager.objPath =
        "/xyz/openbmc_project/software/debug_token_empty_uuid_payload";
    updateManager.createProgressUpdateTimer();
    updateManager.debugToken =
        std::make_unique<DebugToken>(busMock, &updateManager);

    testing::NiceMock<MockdBusHandler> dbusHandler;
    DebugToken debugToken(busMock, &updateManager, dbusHandler);

    FirmwareDeviceIDRecords fwDeviceIDRecords{
        {1,
         {0},
         "VersionEmptyUuidPayload",
         {{PLDM_FWUP_UUID, std::vector<uint8_t>{}}},
         {0}}};
    ComponentImageInfos componentImageInfos{
        {10, deadComponent, 0xFFFFFFFF, 0, 0, 0, 4, "VersionStringEmpty"}};
    std::istringstream package("ABCD");

    EXPECT_NO_THROW({
        debugToken.updateDebugToken(fwDeviceIDRecords, componentImageInfos,
                                    package);
    });
    EXPECT_FALSE(debugToken.isDebugTokenComponentPresent());
}

TEST_F(DebugTokenInternalTest,
       updateDebugTokenThrowsWhenUuidDescriptorPayloadHasWrongVariantType)
{
    MockdBusHandler dbusHandler;
    DebugToken debugToken(busMock, &updateManager, dbusHandler);

    FirmwareDeviceIDRecords fwDeviceIDRecords{
        {1,
         {0},
         "VersionWrongUuidDescriptor",
         {{PLDM_FWUP_UUID,
           std::make_tuple("APSKU",
                           std::vector<uint8_t>{0x01, 0x02, 0x03, 0x04})}},
         {0}}};
    ComponentImageInfos componentImageInfos;
    std::istringstream package("ABCD");

    EXPECT_THROW(
        {
            debugToken.updateDebugToken(fwDeviceIDRecords, componentImageInfos,
                                        package);
        },
        std::bad_variant_access);
}

// Tests for the window where the item updater re-publishes the object.

namespace
{
constexpr auto softwareOther = "/xyz/openbmc_project/software/other";
constexpr auto extendedVersionIface =
    "xyz.openbmc_project.Software.ExtendedVersion";

sdbusplus::message::message makeInterfacesAddedMsg(sdbusplus::bus::bus& bus,
                                                   const std::string& objPath)
{
    pldm::dbus::InterfaceMap interfaces;
    auto msg = bus.new_method_call("org.test", softwareOther,
                                   "org.test.Interface", "Method");
    msg.append(sdbusplus::message::object_path(objPath), interfaces);
    sealAndRewind(msg);
    return msg;
}

FirmwareDeviceIDRecords installTokenRecords()
{
    return FirmwareDeviceIDRecords{
        {1,
         {0},
         "VersionString",
         {{PLDM_FWUP_UUID,
           std::vector<uint8_t>{0x76, 0x91, 0x0D, 0xFA, 0x1E, 0x4C, 0x11, 0xED,
                                0x86, 0x1D, 0x02, 0x42, 0xAC, 0x12, 0x00,
                                0x02}}},
         {0}}};
}
} // namespace

TEST_F(DebugTokenInternalTest, updateDebugTokenInstallWaitsForRepublish)
{
    MockdBusHandler dbusHandler;
    DebugToken debugToken(busMock, &updateManager, dbusHandler);

    EXPECT_CALL(dbusHandler,
                getSubTreePaths(testing::_, testing::_, testing::_))
        .WillRepeatedly(testing::Return(std::vector<std::string>{
            "/xyz/openbmc_project/software/other/deferred"}));
    EXPECT_CALL(dbusHandler,
                getDbusPropertyVariant(testing::_, testing::_, testing::_))
        .WillRepeatedly([](const char*, const char* property,
                           const char*) -> pldm::utils::PropertyValue {
            if (std::string(property) == "UUID")
            {
                return std::string(InstallTokenUUID);
            }
            return std::string("/tmp/debug-token/deferred/token.bin");
        });
    // Install defers both writes to onTokenInterfaceAdded().
    EXPECT_CALL(dbusHandler, setDbusProperty(testing::_, testing::_)).Times(0);

    ComponentImageInfos componentImageInfos{
        {10, deadComponent, 0xFFFFFFFF, 0, 0, 0, 4, "VersionStringInstall"}};
    std::istringstream package("ABCD");

    EXPECT_NO_THROW({
        debugToken.updateDebugToken(installTokenRecords(), componentImageInfos,
                                    package);
    });

    EXPECT_TRUE(debugToken.isDebugTokenComponentPresent());
    EXPECT_NE(debugToken.interfaceAddedMatch, nullptr);
    EXPECT_FALSE(debugToken.tokenStatus);
}

TEST_F(DebugTokenInternalTest, onTokenInterfaceAddedWritesBothProperties)
{
    MockdBusHandler dbusHandler;
    DebugToken debugToken(busMock, &updateManager, dbusHandler);
    debugToken.tokenPath = "/xyz/openbmc_project/software/other/republished";
    debugToken.tokenVersion = "1";
    debugToken.watchTokenInterfaceAdded();

    std::vector<std::string> writtenInterfaces;
    EXPECT_CALL(dbusHandler, setDbusProperty(testing::_, testing::_))
        .Times(2)
        .WillRepeatedly(
            [&writtenInterfaces](const pldm::utils::DBusMapping& dBusMap,
                                 const pldm::utils::PropertyValue&) {
                writtenInterfaces.push_back(dBusMap.interface);
            });

    auto rawBus = sdbusplus::bus::new_default();
    auto msg = makeInterfacesAddedMsg(rawBus, debugToken.tokenPath);
    EXPECT_NO_THROW({ debugToken.onTokenInterfaceAdded(msg); });

    EXPECT_EQ(writtenInterfaces,
              (std::vector<std::string>{extendedVersionIface,
                                        Server::Activation::interface}));
    EXPECT_EQ(debugToken.interfaceAddedMatch, nullptr);
    EXPECT_FALSE(debugToken.tokenStatus);
}

TEST_F(DebugTokenInternalTest, onTokenInterfaceAddedIgnoresOtherObjectPaths)
{
    MockdBusHandler dbusHandler;
    DebugToken debugToken(busMock, &updateManager, dbusHandler);
    debugToken.tokenPath = "/xyz/openbmc_project/software/other/install";
    debugToken.watchTokenInterfaceAdded();

    EXPECT_CALL(dbusHandler, setDbusProperty(testing::_, testing::_)).Times(0);

    auto rawBus = sdbusplus::bus::new_default();
    auto msg = makeInterfacesAddedMsg(
        rawBus, "/xyz/openbmc_project/software/other/erase");
    EXPECT_NO_THROW({ debugToken.onTokenInterfaceAdded(msg); });

    EXPECT_NE(debugToken.interfaceAddedMatch, nullptr);
}

TEST_F(DebugTokenInternalTest,
       onTokenInterfaceAddedIgnoresSignalWhenNotWatching)
{
    MockdBusHandler dbusHandler;
    DebugToken debugToken(busMock, &updateManager, dbusHandler);
    debugToken.tokenPath = "/xyz/openbmc_project/software/other/install";

    EXPECT_CALL(dbusHandler, setDbusProperty(testing::_, testing::_)).Times(0);

    auto rawBus = sdbusplus::bus::new_default();
    auto msg = makeInterfacesAddedMsg(rawBus, debugToken.tokenPath);
    EXPECT_NO_THROW({ debugToken.onTokenInterfaceAdded(msg); });
}

TEST_F(DebugTokenInternalTest, updateDebugTokenEraseFailureStaysTerminal)
{
    // Erase gets no re-publish, so its failure is reported immediately.
    std::vector<sdbusplus::message::object_path> targets;
    updateManager.otherDeviceUpdateManager =
        std::make_unique<OtherDeviceUpdateManager>(busMock, &updateManager,
                                                   targets);
    updateManager.deviceUpdaterMap.clear();
    updateManager.objPath =
        "/xyz/openbmc_project/software/debug_token_erase_terminal";
    updateManager.createProgressUpdateTimer();
    updateManager.debugToken =
        std::make_unique<DebugToken>(busMock, &updateManager);

    testing::NiceMock<MockdBusHandler> dbusHandler;
    DebugToken debugToken(busMock, &updateManager, dbusHandler);

    EXPECT_CALL(dbusHandler,
                getSubTreePaths(testing::_, testing::_, testing::_))
        .WillRepeatedly(testing::Return(std::vector<std::string>{
            "/xyz/openbmc_project/software/other/Debug_Token_Erase"}));
    EXPECT_CALL(dbusHandler,
                getDbusPropertyVariant(testing::_, testing::_, testing::_))
        .WillRepeatedly([](const char*, const char* property,
                           const char*) -> pldm::utils::PropertyValue {
            if (std::string(property) == "UUID")
            {
                return std::string(EraseTokenUUID);
            }
            return std::string("/tmp/debug-token/erase/na.img");
        });
    EXPECT_CALL(dbusHandler, setDbusProperty(testing::_, testing::_))
        .WillRepeatedly([](const pldm::utils::DBusMapping&,
                           const pldm::utils::PropertyValue&) {
            throw sdbusplus::exception::SdBusError(EIO, "ResourceNotFound");
        });

    FirmwareDeviceIDRecords fwDeviceIDRecords;
    ComponentImageInfos componentImageInfos;
    std::istringstream package("");

    EXPECT_NO_THROW({
        debugToken.updateDebugToken(fwDeviceIDRecords, componentImageInfos,
                                    package);
    });

    EXPECT_EQ(debugToken.interfaceAddedMatch, nullptr);
}

class DebugTokenActivationFailureTest :
    public DebugTokenInternalTest,
    public testing::WithParamInterface<int>
{};

TEST_P(DebugTokenActivationFailureTest, activationFailureRemovesCallbacks)
{
    testing::NiceMock<MockdBusHandler> dbusHandler;
    DebugToken token(busMock, &updateManager, dbusHandler);
    token.tokenPath = "/xyz/openbmc_project/software/other/Debug_Token_Erase";
    for (const auto* interface :
         {Server::Activation::interface, Server::ActivationProgress::interface})
    {
        token.activationMatches.emplace_back(
            busMock,
            sdbusplus::bus::match::rules::propertiesChanged(token.tokenPath,
                                                            interface),
            [&token](sdbusplus::message::message& msg) {
                token.onActivationChangedMsg(msg);
            });
    }
    ASSERT_EQ(token.activationMatches.size(), 2);
    EXPECT_CALL(dbusHandler, setDbusProperty(testing::_, testing::_))
        .WillOnce([error = GetParam()](const auto&, const auto&) {
            throw sdbusplus::exception::SdBusError(error, "Activation failed");
        });

    EXPECT_FALSE(token.activate());
    EXPECT_TRUE(token.activationMatches.empty());
}

TEST_P(DebugTokenActivationFailureTest,
       eraseFailureContinuesOnceAndIgnoresLateSignals)
{
    constexpr mctp_eid_t eid = 48;
    constexpr uint16_t componentId = 0xFF02;
    const std::string componentName = "HGX_FW_SXM_SMA_0";
    const std::string version = "0024.01.0414.0000";
    FirmwareDeviceIDRecord record{0, {0}, "SMA", {}, {}};
    ComponentImageInfos images{
        {10, componentId, 0xFFFFFFFF, 0, 0, 0, 1, version}};
    std::istringstream package("x");
    componentNameMap[eid] = {{componentId, componentName}};
    updateManager.parser =
        std::make_unique<PackageParser>(1, "test-package", 8, 1);
    updateManager.parser->componentImageInfos = images;
    updateManager.totalNumComponentUpdates = 1;
    updateManager.objPath = "/xyz/openbmc_project/software/token_failure_flow";
    updateManager.createProgressUpdateTimer();
    updateManager.otherDeviceUpdateManager =
        std::make_unique<OtherDeviceUpdateManager>(
            busMock, &updateManager,
            std::vector<sdbusplus::message::object_path>{});
    auto activation = std::make_unique<RecordingActivation>(
        busMock, updateManager.objPath, &updateManager);
    auto* activationPtr = activation.get();
    activationPtr->activation(Server::Activation::Activations::Activating);
    updateManager.activation = std::move(activation);
    updateManager.deviceUpdaterMap.emplace(
        eid, std::make_unique<DeviceUpdater>(
                 eid, package, record, images, ComponentInfo{},
                 ComponentIdNameMap{}, 512, &updateManager));
    auto& device = *updateManager.deviceUpdaterMap.at(eid);

    testing::NiceMock<MockdBusHandler> dbusHandler;
    const std::string tokenPath =
        "/xyz/openbmc_project/software/other/Debug_Token_Erase";
    EXPECT_CALL(dbusHandler,
                getSubTreePaths(testing::_, testing::_, testing::_))
        .WillRepeatedly(testing::Return(std::vector<std::string>{tokenPath}));
    EXPECT_CALL(dbusHandler,
                getDbusPropertyVariant(testing::_, testing::_, testing::_))
        .WillRepeatedly([](const char*, const char* property,
                           const char*) -> pldm::utils::PropertyValue {
            return std::string(property) == "UUID"
                       ? std::string(EraseTokenUUID)
                       : std::string("/tmp/debug-token/erase/na.img");
        });
    EXPECT_CALL(dbusHandler, setDbusProperty(testing::_, testing::_))
        .Times(2)
        .WillRepeatedly([error = GetParam()](const auto& mapping, const auto&) {
            if (mapping.propertyName == "RequestedActivation")
            {
                throw sdbusplus::exception::SdBusError(error,
                                                       "Activation failed");
            }
        });

    // Use actual bus dispatch: directly calling the callback bypasses cleanup.
    auto tokenBus = sdbusplus::bus::new_bus();
    auto providerBus = sdbusplus::bus::new_bus();
    unsigned delivered = 0;
    // Count only this test's provider, even when the bus is shared.
    sdbusplus::bus::match_t witness(
        tokenBus,
        MatchRules::propertiesChanged(tokenPath,
                                      Server::Activation::interface) +
            MatchRules::sender(providerBus.get_unique_name()),
        [&delivered](sdbusplus::message::message&) { ++delivered; });
    DebugToken token(tokenBus, &updateManager, dbusHandler);
    auto& connection =
        pldm::utils::RecordingAsioConnectionProvider::getAsioConnection();
    connection->reset();

    token.updateDebugToken({}, {}, package);

    EXPECT_TRUE(token.activationMatches.empty());
    ASSERT_NE(device.pldmRequest, nullptr);
    ASSERT_EQ(connection->loggingCalls.size(), 2U);
    EXPECT_EQ(connection->loggingCalls[0].messageId, debugTokenEraseFailed);
    EXPECT_EQ(connection->loggingCalls[0].severity,
              "xyz.openbmc_project.Logging.Entry.Level.Critical");
    EXPECT_EQ(connection->loggingCalls[1].messageId, targetDetermined);
    EXPECT_EQ(connection->loggingCalls[1].severity,
              "xyz.openbmc_project.Logging.Entry.Level.Informational");
    EXPECT_EQ(
        connection->loggingCalls[1].additionalData.at("REDFISH_MESSAGE_ARGS"),
        componentName + "," + version);

    auto deliverSignal = [&](Server::Activation::Activations state) {
        auto signal = providerBus.new_signal(
            tokenPath.c_str(), "org.freedesktop.DBus.Properties",
            "PropertiesChanged");
        signal.append(
            std::string(Server::Activation::interface),
            pldm::dbus::PropertyMap{
                {"Activation",
                 Server::Activation::convertActivationsToString(state)}},
            std::vector<std::string>{});
        signal.signal_send();
        providerBus.flush();
        const auto expected = delivered + 1;
        const auto deadline = steady_clock::now() + seconds(2);
        while (delivered < expected && steady_clock::now() < deadline)
        {
            while (tokenBus.process_discard())
            {}
            if (delivered < expected)
            {
                tokenBus.wait(10000);
            }
        }
        EXPECT_EQ(delivered, expected);
        while (tokenBus.process_discard())
        {}
    };

    deliverSignal(Server::Activation::Activations::Active);
    EXPECT_EQ(connection->loggingCalls.size(), 2U);
    EXPECT_TRUE(updateManager.deviceUpdateCompletionMap.empty());
    EXPECT_EQ(activationPtr->lastValue,
              Server::Activation::Activations::Activating);

    // Complete the simulated device once, without running its transport defer.
    device.pldmRequest.reset();
    updateManager.updateDeviceCompletion(eid, true, {componentName});
    ASSERT_EQ(connection->loggingCalls.size(), 3U);
    EXPECT_EQ(connection->loggingCalls[2].messageId, awaitToActivate);
    EXPECT_EQ(connection->loggingCalls[2].severity,
              "xyz.openbmc_project.Logging.Entry.Level.Informational");

    deliverSignal(Server::Activation::Activations::Failed);
    EXPECT_EQ(connection->loggingCalls.size(), 3U);
    EXPECT_EQ(device.pldmRequest, nullptr);
    ASSERT_EQ(updateManager.deviceUpdateCompletionMap.size(), 1U);
    EXPECT_TRUE(updateManager.deviceUpdateCompletionMap.at(eid));
    EXPECT_EQ(updateManager.compUpdateCompletedCount, 1U);
    EXPECT_EQ(activationPtr->lastValue,
              Server::Activation::Activations::Active);
    connection->reset();
}

INSTANTIATE_TEST_SUITE_P(TimeoutAndFailure, DebugTokenActivationFailureTest,
                         testing::Values(ETIMEDOUT, EIO));
