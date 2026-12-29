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

#include "common/dBusAsyncUtils.hpp"
#include "common/test/mocked_utils.hpp"
#include "fw-update/dbusutil.hpp"
#include "fw-update/other_device_update_manager.hpp"
#include "fw-update/update_manager.hpp"
#include "requester/handler.hpp"
#include "requester/test/mock_request.hpp"
#include "test/test_instance_id.hpp"

#include <systemd/sd-bus.h>
#include <systemd/sd-event.h>

#include <sdbusplus/async.hpp>
#include <sdbusplus/bus.hpp>
#include <sdbusplus/exception.hpp>
#include <sdbusplus/message.hpp>
#include <sdbusplus/sdbus.hpp>
#include <sdbusplus/test/sdbus_mock.hpp>

#include <cstddef>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <tuple>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

using namespace pldm;
using namespace pldm::fw_update;
using namespace std::chrono;

namespace
{

size_t syncExtractOtherDevicePkgs(
    OtherDeviceUpdateManager& otherDeviceUpdateManager,
    const FirmwareDeviceIDRecords& fwDeviceIDRecords,
    const ComponentImageInfos& compImageInfos)
{
    auto task = otherDeviceUpdateManager.extractOtherDevicePkgs(
        fwDeviceIDRecords, compImageInfos);
    auto result = stdexec::sync_wait(std::move(task));
    if (!result.has_value())
    {
        ADD_FAILURE() << "extractOtherDevicePkgs did not complete";
        return 0;
    }
    return std::get<0>(result.value());
}

} // namespace

class OtherDeviceUpdateManagerTest : public testing::Test
{
  protected:
    OtherDeviceUpdateManagerTest() :
        busMock(sdbusplus::get_mocked_new(&sdbusMock)),
        event(sdeventplus::Event::get_default()),
        reqHandler(nullptr, event, instanceIdDb, false, seconds(1), 2,
                   milliseconds(100)),
        updateManager(event, reqHandler, instanceIdDb, descriptorMap,
                      componentInfoMap, componentNameMap, true, nullptr)
    {}

    void swapStaticDbusBus()
    {
        auto& staticBus = pldm::utils::DBusHandler::getBus();
        savedStaticBus.emplace(std::move(staticBus));
        staticBus = sdbusplus::get_mocked_new(&sdbusMock);
        staticBusSwapped = true;
    }

    /* Completions reach UpdateManager, which counts the images of the
     * OtherDeviceUpdateManager it owns. */
    OtherDeviceUpdateManager& ownedOtherDeviceUpdateManager(
        std::vector<sdbusplus::object_path> targets = {})
    {
        updateManager.otherDeviceUpdateManager =
            std::make_unique<OtherDeviceUpdateManager>(busMock, &updateManager,
                                                       targets);
        return *updateManager.otherDeviceUpdateManager;
    }

    /* One item updater object as buildDeviceDescriptorMap() discovers it */
    static void mockItemUpdater(const std::string& objPath,
                                const std::string& service,
                                const std::string& uuid, uint64_t timeout)
    {
        pldm::utils::dbusAsyncMock::getSubTree =
            [=](const std::string&, int, const pldm::dbus::Interfaces&)
            -> pldm::utils::GetSubTreeResponse {
            return {{objPath,
                     {{service,
                       {"xyz.openbmc_project.Common.UUID",
                        "xyz.openbmc_project.Inventory.Decorator.SKU"}}}}};
        };
        pldm::utils::dbusAsyncMock::getProperty =
            [=](const std::string&, const std::string& property,
                const std::string&,
                const std::string&) -> pldm::utils::PropertyValue {
            if (property == "UUID")
            {
                return uuid;
            }
            if (property == "SKU")
            {
                return std::string("0X01020304");
            }
            return timeout;
        };
    }

    void TearDown() override
    {
        pldm::utils::RecordingAsioConnectionProvider::getAsioConnection()
            ->reset();
#ifdef MOCK_DBUS_ASYNC_UTILS
        pldm::utils::dbusAsyncMock::reset();
#endif
        if (staticBusSwapped)
        {
            pldm::utils::DBusHandler::getBus() = std::move(*savedStaticBus);
            savedStaticBus.reset();
            staticBusSwapped = false;
        }
    }

    testing::NiceMock<sdbusplus::SdBusMock> sdbusMock;
    sdbusplus::bus_t busMock;
    std::vector<sdbusplus::object_path> updatePolicyTargets;
    std::optional<sdbusplus::bus_t> savedStaticBus;
    bool staticBusSwapped = false;
    sdeventplus::Event event;
    TestInstanceIdDb instanceIdDb;
    requester::Handler<requester::Request> reqHandler;
    DescriptorMap descriptorMap;
    ComponentInfoMap componentInfoMap;
    ComponentNameMap componentNameMap;
    UpdateManager updateManager;
};

static void sealAndRewind(sdbusplus::message::message& msg)
{
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);
}

TEST_F(OtherDeviceUpdateManagerTest, activate)
{
    auto& connection =
        pldm::utils::RecordingAsioConnectionProvider::getAsioConnection();
    connection->reset();
    OtherDeviceUpdateManager otherDeviceUpdateManager(busMock, &updateManager,
                                                      updatePolicyTargets);

    EXPECT_NO_THROW(otherDeviceUpdateManager.activate(-1));
    EXPECT_TRUE(connection->unmatchedCalls.empty());
}

TEST_F(OtherDeviceUpdateManagerTest, activateStartsUpdateOnEveryTarget)
{
    auto& connection =
        pldm::utils::RecordingAsioConnectionProvider::getAsioConnection();
    connection->reset();
    OtherDeviceUpdateManager otherDeviceUpdateManager(busMock, &updateManager,
                                                      updatePolicyTargets);
    otherDeviceUpdateManager.uuidMappings["UUID_A"] = {
        "svc.a", "/xyz/openbmc_project/software/a"};
    otherDeviceUpdateManager.uuidMappings["UUID_B"] = {
        "svc.b", "/xyz/openbmc_project/software/b"};
    otherDeviceUpdateManager.recoveryUpdaterPaths = {
        "/xyz/openbmc_project/software/a"};

    otherDeviceUpdateManager.activate(-1);

    // Per target: the object is watched, then StartUpdate with its five
    // arguments.
    ASSERT_EQ(connection->unmatchedCalls.size(), 2u);
    EXPECT_EQ(connection->unmatchedCalls[0].argumentCount, 9u);
    EXPECT_EQ(otherDeviceUpdateManager.activationMatches.size(), 2u);
    EXPECT_EQ(otherDeviceUpdateManager.otherDevices.size(), 2u);
    EXPECT_TRUE(otherDeviceUpdateManager.otherDevices
                    .at("/xyz/openbmc_project/software/a")
                    ->isRecovery);
    EXPECT_FALSE(otherDeviceUpdateManager.otherDevices
                     .at("/xyz/openbmc_project/software/b")
                     ->isRecovery);
    EXPECT_TRUE(updateManager.otherDeviceCompleted.empty());
}

TEST_F(OtherDeviceUpdateManagerTest, activateReportsAFailedStartUpdate)
{
    auto& connection =
        pldm::utils::RecordingAsioConnectionProvider::getAsioConnection();
    connection->reset();
    connection->nextError =
        boost::system::errc::make_error_code(boost::system::errc::io_error);
    auto& otherDeviceUpdateManager = ownedOtherDeviceUpdateManager();
    const std::string uuid = "UUID_ACTIVATE_1";
    otherDeviceUpdateManager.uuidMappings[uuid] = {
        "svc", "/xyz/openbmc_project/software/other/activate_1"};
    updateManager.deviceUpdaterMap.emplace(0x1, nullptr);
    updateManager.totalNumComponentUpdates = 2;

    otherDeviceUpdateManager.activate(-1);
    connection->nextError.clear();

    ASSERT_TRUE(updateManager.otherDeviceCompleted.contains(uuid));
    EXPECT_FALSE(updateManager.otherDeviceCompleted[uuid]);
    ASSERT_EQ(connection->loggingCalls.size(), 1u);
    EXPECT_EQ(connection->loggingCalls.front().messageId,
              resourceErrorDetected);
}

TEST_F(OtherDeviceUpdateManagerTest, onActivationChangedMsg)
{
    OtherDeviceUpdateManager otherDeviceUpdateManager(busMock, &updateManager,
                                                      updatePolicyTargets);

    std::variant<bool, uint8_t, int16_t, uint16_t, int32_t, uint32_t, int64_t,
                 uint64_t, double, std::string, std::vector<uint8_t>,
                 std::vector<uint64_t>>
        value{"test"};

    pldm::dbus::PropertyMap properties;

    properties.insert(
        std::pair<std::string,
                  std::variant<bool, uint8_t, int16_t, uint16_t, int32_t,
                               uint32_t, int64_t, uint64_t, double, std::string,
                               std::vector<uint8_t>, std::vector<uint64_t>>>(
            "/xyz/openbmc_project/pldm", value));

    EXPECT_NO_THROW({
        otherDeviceUpdateManager.onActivationChanged(
            "/xyz/openbmc_project/pldm", properties);
    });
}

TEST_F(OtherDeviceUpdateManagerTest, getNumberOfProcessedImages)
{
    int expectedResult(0);

    OtherDeviceUpdateManager otherDeviceUpdateManager(busMock, &updateManager,
                                                      updatePolicyTargets);

    int result = otherDeviceUpdateManager.getNumberOfProcessedImages();

    EXPECT_EQ(result, expectedResult);
}

TEST_F(OtherDeviceUpdateManagerTest, getValidTargets)
{
    int expectedResult(0);

    OtherDeviceUpdateManager otherDeviceUpdateManager(busMock, &updateManager,
                                                      updatePolicyTargets);

    size_t result = otherDeviceUpdateManager.getValidTargets();

    EXPECT_EQ(result, expectedResult);
}

TEST_F(OtherDeviceUpdateManagerTest, getMaxItemUpdaterTimeoutSec_emptySet)
{
    OtherDeviceUpdateManager otherDeviceUpdateManager(busMock, &updateManager,
                                                      updatePolicyTargets);
    // No Item Updater paths registered in otherDevices yet; the function
    // must return 0 so callers can fall back to FIRMWARE_UPDATE_TIME.
    EXPECT_EQ(otherDeviceUpdateManager.getMaxItemUpdaterTimeoutSec(), 0u);
}

TEST_F(OtherDeviceUpdateManagerTest, extractOtherDevicePkgs)
{
    int expectedResult(0);

    OtherDeviceUpdateManager otherDeviceUpdateManager(busMock, &updateManager,
                                                      updatePolicyTargets);

    FirmwareDeviceIDRecords fwDeviceIDRecords{
        {1,
         {0},
         "VersionString2",
         {{PLDM_FWUP_UUID,
           std::vector<uint8_t>{0x16, 0x20, 0x23, 0xC9, 0x3E, 0xC5, 0x41, 0x15,
                                0x95, 0xF4, 0x48, 0x70, 0x1D, 0x49, 0xD6,
                                0x75}}},
         {},
         {}},
    };

    ComponentImageInfos compImageInfos{
        {10, 100, 0xFFFFFFFF, 0, 0, 139, 27, "VersionString2"}};

    size_t result = syncExtractOtherDevicePkgs(
        otherDeviceUpdateManager, fwDeviceIDRecords, compImageInfos);

    EXPECT_EQ(result, expectedResult);
}

TEST_F(OtherDeviceUpdateManagerTest, fetchDescriptorsFromPackage_ValidUuidSku)
{
    OtherDeviceUpdateManager otherDeviceUpdateManager(busMock, &updateManager,
                                                      updatePolicyTargets);

    FirmwareDeviceIDRecord fwDeviceIDRecord = {
        1,
        {0x00},
        "VersionString2",
        {{PLDM_FWUP_UUID,
          std::vector<uint8_t>{0x16, 0x20, 0x23, 0xC9, 0x3E, 0xC5, 0x41, 0x15,
                               0x95, 0xF4, 0x48, 0x70, 0x1D, 0x49, 0xD6, 0x75}},
         {PLDM_FWUP_VENDOR_DEFINED,
          std::make_tuple("APSKU",
                          std::vector<uint8_t>{0x01, 0x02, 0x03, 0x04})}},
        {},
        {}};

    auto result =
        otherDeviceUpdateManager.fetchDescriptorsFromPackage(fwDeviceIDRecord);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->first, "162023C93EC5411595F448701D49D675");
    EXPECT_EQ(result->second, "0X01020304");
}

TEST_F(OtherDeviceUpdateManagerTest,
       fetchDescriptorsFromPackage_InvalidSkuDescriptorSize)
{
    OtherDeviceUpdateManager otherDeviceUpdateManager(busMock, &updateManager,
                                                      updatePolicyTargets);

    FirmwareDeviceIDRecord fwDeviceIDRecord = {
        1,
        {0x00},
        "VersionString2",
        {{PLDM_FWUP_UUID,
          std::vector<uint8_t>{0x16, 0x20, 0x23, 0xC9, 0x3E, 0xC5, 0x41, 0x15,
                               0x95, 0xF4, 0x48, 0x70, 0x1D, 0x49, 0xD6, 0x75}},
         {PLDM_FWUP_VENDOR_DEFINED,
          std::make_tuple("APSKU", std::vector<uint8_t>{0x01, 0x02, 0x03})}},
        {},
        {}};

    auto result =
        otherDeviceUpdateManager.fetchDescriptorsFromPackage(fwDeviceIDRecord);
    EXPECT_FALSE(result.has_value());
}

TEST_F(OtherDeviceUpdateManagerTest, onActivationChangedUpdatesTrackedEntry)
{
    OtherDeviceUpdateManager otherDeviceUpdateManager(busMock, &updateManager,
                                                      updatePolicyTargets);
    auto tracked = std::make_unique<OtherDeviceUpdateActivation>();
    tracked->activationState = Server::Activation::Activations::Ready;
    otherDeviceUpdateManager.otherDevices["/xyz/openbmc_project/software/other/"
                                          "entry"] = std::move(tracked);

    pldm::dbus::PropertyMap properties;
    properties.emplace(
        "Activation",
        std::string("xyz.openbmc_project.Software.Activation.Activations."
                    "Active"));

    otherDeviceUpdateManager.onActivationChanged(
        "/xyz/openbmc_project/software/other/entry", properties);

    EXPECT_EQ(otherDeviceUpdateManager
                  .otherDevices["/xyz/openbmc_project/software/other/entry"]
                  ->activationState,
              Server::Activation::Activations::Active);
}

TEST_F(OtherDeviceUpdateManagerTest,
       onActivationChangedMissingPropertiesLeavesStateUnchanged)
{
    OtherDeviceUpdateManager otherDeviceUpdateManager(busMock, &updateManager,
                                                      updatePolicyTargets);
    const std::string objPath = "/xyz/openbmc_project/software/other/entry5";
    auto tracked = std::make_unique<OtherDeviceUpdateActivation>();
    tracked->activationState = Server::Activation::Activations::Ready;
    otherDeviceUpdateManager.otherDevices[objPath] = std::move(tracked);

    pldm::dbus::PropertyMap properties;
    properties.emplace("Unrelated", std::string("value"));
    otherDeviceUpdateManager.onActivationChanged(objPath, properties);
    otherDeviceUpdateManager.onActivationChanged(
        "/xyz/openbmc_project/software/other/not_present", properties);

    EXPECT_EQ(otherDeviceUpdateManager.otherDevices[objPath]->activationState,
              Server::Activation::Activations::Ready);
}

TEST_F(OtherDeviceUpdateManagerTest,
       onActivationChangedMsgActiveMarksOtherDeviceComplete)
{
    auto& otherDeviceUpdateManager = ownedOtherDeviceUpdateManager();
    const std::string objPath = "/xyz/openbmc_project/software/other/entry2";
    const std::string uuid = "UUID_ENTRY2";

    auto tracked = std::make_unique<OtherDeviceUpdateActivation>();
    tracked->uuid = uuid;
    tracked->activationState = Server::Activation::Activations::Ready;
    otherDeviceUpdateManager.otherDevices[objPath] = std::move(tracked);
    otherDeviceUpdateManager.uuidMappings.try_emplace(uuid);

    updateManager.deviceUpdaterMap.emplace(0x1, nullptr);
    updateManager.totalNumComponentUpdates = 2;
    updateManager.compUpdateCompletedCount = 0;

    pldm::dbus::PropertyMap properties;
    properties.emplace(
        "Activation",
        std::string("xyz.openbmc_project.Software.Activation.Activations."
                    "Active"));

    auto rawBus = sdbusplus::bus::new_default();
    auto msg = rawBus.new_method_call("org.test", objPath.c_str(),
                                      "org.test.Interface", "Method");
    msg.append(std::string(Server::Activation::interface), properties);
    sealAndRewind(msg);

    EXPECT_NO_THROW({ otherDeviceUpdateManager.onActivationChangedMsg(msg); });
    EXPECT_TRUE(updateManager.otherDeviceCompleted.contains(uuid));
    EXPECT_TRUE(updateManager.otherDeviceCompleted[uuid]);
    EXPECT_NE(updateManager.listCompNames.find("entry2"), std::string::npos);
}

TEST_F(OtherDeviceUpdateManagerTest, onActivationChangedMsgIgnoresUnknownPath)
{
    OtherDeviceUpdateManager otherDeviceUpdateManager(busMock, &updateManager,
                                                      updatePolicyTargets);
    pldm::dbus::PropertyMap properties;
    properties.emplace(
        "Activation",
        std::string("xyz.openbmc_project.Software.Activation.Activations."
                    "Active"));

    auto rawBus = sdbusplus::bus::new_default();
    auto msg = rawBus.new_method_call(
        "org.test", "/xyz/openbmc_project/software/other/unknown",
        "org.test.Interface", "Method");
    msg.append(std::string(Server::Activation::interface), properties);
    sealAndRewind(msg);

    EXPECT_NO_THROW({ otherDeviceUpdateManager.onActivationChangedMsg(msg); });
    EXPECT_TRUE(updateManager.otherDeviceCompleted.empty());
}

TEST_F(OtherDeviceUpdateManagerTest,
       buildDeviceDescriptorMapCachesRecoveryUpdaters)
{
    const std::string updaterTypeIface = "com.nvidia.Software.UpdaterType";
    const std::string recoveryPath =
        "/xyz/openbmc_project/software/other/recovery_updater";
    const std::string standardPath =
        "/xyz/openbmc_project/software/other/standard_updater";
    const std::string noTypePath =
        "/xyz/openbmc_project/software/other/no_type_updater";

    pldm::utils::dbusAsyncMock::getSubTree =
        [&](const std::string&, int,
            const pldm::dbus::Interfaces&) -> pldm::utils::GetSubTreeResponse {
        const std::vector<std::string> withType{
            "xyz.openbmc_project.Common.UUID", updaterTypeIface};
        return {{recoveryPath, {{"com.nvidia.Recovery", withType}}},
                {standardPath, {{"com.nvidia.Standard", withType}}},
                {noTypePath,
                 {{"com.nvidia.NoType", {"xyz.openbmc_project.Common.UUID"}}}}};
    };
    int typeReads = 0;
    pldm::utils::dbusAsyncMock::getProperty =
        [&](const std::string& path, const std::string& property,
            const std::string& interface,
            const std::string&) -> pldm::utils::PropertyValue {
        if (property == "UUID")
        {
            return std::string{"UUID_"} +
                   std::filesystem::path(path).filename().string();
        }
        EXPECT_EQ(interface, updaterTypeIface);
        EXPECT_NE(path, noTypePath);
        ++typeReads;
        return std::string{path == recoveryPath
                               ? "com.nvidia.Software.UpdaterType.Types."
                                 "Recovery"
                               : "com.nvidia.Software.UpdaterType.Types."
                                 "Standard"};
    };

    OtherDeviceUpdateManager otherDeviceUpdateManager(busMock, &updateManager,
                                                      updatePolicyTargets);
    stdexec::sync_wait(otherDeviceUpdateManager.buildDeviceDescriptorMap());

    EXPECT_EQ(typeReads, 2);
    EXPECT_EQ(otherDeviceUpdateManager.recoveryUpdaterPaths,
              std::set<std::string>{recoveryPath});
}

TEST_F(OtherDeviceUpdateManagerTest,
       onActivationChangedMsgActiveRecoveryOmitsComponentName)
{
    auto& otherDeviceUpdateManager = ownedOtherDeviceUpdateManager();
    const std::string objPath =
        "/xyz/openbmc_project/software/other/recovery_active";
    const std::string uuid = "UUID_RECOVERY_ACTIVE";

    auto tracked = std::make_unique<OtherDeviceUpdateActivation>();
    tracked->uuid = uuid;
    tracked->activationState = Server::Activation::Activations::Ready;
    tracked->isRecovery = true;
    otherDeviceUpdateManager.otherDevices[objPath] = std::move(tracked);
    otherDeviceUpdateManager.uuidMappings.try_emplace(uuid);
    // No target filtering: a standard updater would be listed here.
    otherDeviceUpdateManager.targets.clear();

    updateManager.deviceUpdaterMap.emplace(0x1, nullptr);
    updateManager.totalNumComponentUpdates = 2;
    updateManager.compUpdateCompletedCount = 0;
    updateManager.listCompNames.clear();

    pldm::dbus::PropertyMap properties;
    properties.emplace(
        "Activation",
        std::string("xyz.openbmc_project.Software.Activation.Activations."
                    "Active"));
    auto rawBus = sdbusplus::bus::new_default();
    auto msg = rawBus.new_method_call("org.test", objPath.c_str(),
                                      "org.test.Interface", "Method");
    msg.append(std::string(Server::Activation::interface), properties);
    sealAndRewind(msg);

    EXPECT_NO_THROW({ otherDeviceUpdateManager.onActivationChangedMsg(msg); });
    EXPECT_TRUE(updateManager.otherDeviceCompleted.contains(uuid));
    EXPECT_TRUE(updateManager.otherDeviceCompleted[uuid]);
    EXPECT_TRUE(updateManager.listCompNames.empty());
}

TEST_F(OtherDeviceUpdateManagerTest,
       onActivationChangedMsgFailedMarksOtherDeviceFailed)
{
    auto& otherDeviceUpdateManager = ownedOtherDeviceUpdateManager();
    const std::string objPath = "/xyz/openbmc_project/software/other/entry3";
    const std::string uuid = "UUID_ENTRY3";

    auto tracked = std::make_unique<OtherDeviceUpdateActivation>();
    tracked->uuid = uuid;
    tracked->activationState = Server::Activation::Activations::Ready;
    otherDeviceUpdateManager.otherDevices[objPath] = std::move(tracked);
    otherDeviceUpdateManager.uuidMappings.try_emplace(uuid);
    otherDeviceUpdateManager.targets.clear();
    otherDeviceUpdateManager.targets.emplace_back(
        "/xyz/openbmc_project/software/other/not_matching");

    updateManager.deviceUpdaterMap.emplace(0x1, nullptr);
    updateManager.totalNumComponentUpdates = 2;
    updateManager.compUpdateCompletedCount = 0;

    pldm::dbus::PropertyMap properties;
    properties.emplace(
        "Activation",
        std::string("xyz.openbmc_project.Software.Activation.Activations."
                    "Failed"));
    auto rawBus = sdbusplus::bus::new_default();
    auto msg = rawBus.new_method_call("org.test", objPath.c_str(),
                                      "org.test.Interface", "Method");
    msg.append(std::string(Server::Activation::interface), properties);
    sealAndRewind(msg);

    EXPECT_NO_THROW({ otherDeviceUpdateManager.onActivationChangedMsg(msg); });
    EXPECT_TRUE(updateManager.otherDeviceCompleted.contains(uuid));
    EXPECT_FALSE(updateManager.otherDeviceCompleted[uuid]);
}

TEST_F(OtherDeviceUpdateManagerTest,
       onActivationChangedMsgActiveWithTargetMismatchSkipsCompName)
{
    auto& otherDeviceUpdateManager = ownedOtherDeviceUpdateManager();
    const std::string objPath = "/xyz/openbmc_project/software/other/entry4";
    const std::string uuid = "UUID_ENTRY4";

    auto tracked = std::make_unique<OtherDeviceUpdateActivation>();
    tracked->uuid = uuid;
    tracked->activationState = Server::Activation::Activations::Ready;
    otherDeviceUpdateManager.otherDevices[objPath] = std::move(tracked);
    otherDeviceUpdateManager.uuidMappings.try_emplace(uuid);
    otherDeviceUpdateManager.targets.clear();
    otherDeviceUpdateManager.targets.emplace_back(
        "/xyz/openbmc_project/software/other/not_matching");

    updateManager.deviceUpdaterMap.emplace(0x1, nullptr);
    updateManager.totalNumComponentUpdates = 2;
    updateManager.compUpdateCompletedCount = 0;
    updateManager.listCompNames.clear();

    pldm::dbus::PropertyMap properties;
    properties.emplace(
        "Activation",
        std::string("xyz.openbmc_project.Software.Activation.Activations."
                    "Active"));
    auto rawBus = sdbusplus::bus::new_default();
    auto msg = rawBus.new_method_call("org.test", objPath.c_str(),
                                      "org.test.Interface", "Method");
    msg.append(std::string(Server::Activation::interface), properties);
    sealAndRewind(msg);

    EXPECT_NO_THROW({ otherDeviceUpdateManager.onActivationChangedMsg(msg); });
    EXPECT_TRUE(updateManager.otherDeviceCompleted.contains(uuid));
    EXPECT_TRUE(updateManager.otherDeviceCompleted[uuid]);
    EXPECT_TRUE(updateManager.listCompNames.empty());
}

TEST_F(OtherDeviceUpdateManagerTest,
       updateValidTargetsCountsOnlyNonEmptyUuidAndIgnoresErrors)
{
    MockdBusHandler dbusHandler;
    const std::string objPathA = "/xyz/openbmc_project/software/other/a";
    const std::string objPathB = "/xyz/openbmc_project/software/other/b";
    const std::string objPathC = "/xyz/openbmc_project/software/other/c";

    EXPECT_CALL(dbusHandler,
                getSubTreePaths(testing::_, testing::_, testing::_))
        .WillRepeatedly(testing::Return(
            std::vector<std::string>{objPathA, objPathB, objPathC}));
    EXPECT_CALL(dbusHandler,
                getDbusPropertyVariant(testing::_, testing::_, testing::_))
        .WillRepeatedly([&](const char* objectPath, const char* property,
                            const char*) -> pldm::utils::PropertyValue {
            if (std::string(property) != "UUID")
            {
                throw std::runtime_error("only UUID is expected");
            }
            if (std::string(objectPath) == objPathA)
            {
                return std::string("ABCDEF");
            }
            if (std::string(objectPath) == objPathB)
            {
                return std::string("");
            }
            if (std::string(objectPath) == objPathC)
            {
                throw std::runtime_error("uuid lookup failed");
            }
            throw std::runtime_error("unexpected object path");
        });

    OtherDeviceUpdateManager otherDeviceUpdateManager(
        busMock, &updateManager, updatePolicyTargets, dbusHandler);
    otherDeviceUpdateManager.updateValidTargets();

    EXPECT_EQ(otherDeviceUpdateManager.getValidTargets(), 1);
}

TEST_F(OtherDeviceUpdateManagerTest,
       extractOtherDevicePkgsProcessesSingleMatchingImage)
{
    const std::string objPath = "/xyz/openbmc_project/software/other/match";
    const std::string uuid = "76910DFA1E4C11ED861D0242AC120002";
    mockItemUpdater(objPath, "com.nvidia.Match", uuid, 300);
    OtherDeviceUpdateManager otherDeviceUpdateManager(busMock, &updateManager,
                                                      updatePolicyTargets);

    FirmwareDeviceIDRecords fwDeviceIDRecords{
        {1,
         {0},
         "VersionString",
         {{PLDM_FWUP_UUID,
           std::vector<uint8_t>{0x76, 0x91, 0x0D, 0xFA, 0x1E, 0x4C, 0x11, 0xED,
                                0x86, 0x1D, 0x02, 0x42, 0xAC, 0x12, 0x00,
                                0x02}},
          {PLDM_FWUP_VENDOR_DEFINED,
           std::make_tuple("APSKU",
                           std::vector<uint8_t>{0x01, 0x02, 0x03, 0x04})}},
         {0},
         {}}};
    ComponentImageInfos compImageInfos{
        {10, 100, 0xFFFFFFFF, 0, 0, 0, 4, "VersionString2"}};

    EXPECT_EQ(syncExtractOtherDevicePkgs(otherDeviceUpdateManager,
                                         fwDeviceIDRecords, compImageInfos),
              1);
    const auto& target = otherDeviceUpdateManager.uuidMappings.at(uuid);
    EXPECT_EQ(target.first, "com.nvidia.Match");
    EXPECT_EQ(target.second, objPath);
    EXPECT_EQ(otherDeviceUpdateManager.getMaxItemUpdaterTimeoutSec(), 300u);
}

TEST_F(OtherDeviceUpdateManagerTest,
       extractOtherDevicePkgsSkipsInvalidAndUnmatchedRecords)
{
    mockItemUpdater("/xyz/openbmc_project/software/other/match2",
                    "com.nvidia.Item", "76910DFA1E4C11ED861D0242AC120002", 180);
    OtherDeviceUpdateManager otherDeviceUpdateManager(busMock, &updateManager,
                                                      updatePolicyTargets);

    FirmwareDeviceIDRecords fwDeviceIDRecords{
        // Invalid APSKU size => fetchDescriptorsFromPackage returns nullopt
        {1,
         {0},
         "VersionInvalidSku",
         {{PLDM_FWUP_UUID,
           std::vector<uint8_t>{0x76, 0x91, 0x0D, 0xFA, 0x1E, 0x4C, 0x11, 0xED,
                                0x86, 0x1D, 0x02, 0x42, 0xAC, 0x12, 0x00,
                                0x02}},
          {PLDM_FWUP_VENDOR_DEFINED,
           std::make_tuple("APSKU", std::vector<uint8_t>{0x01, 0x02, 0x03})}},
         {0},
         {}},
        // No UUID descriptor => empty UUID
        {1,
         {0},
         "VersionNoUuid",
         {{PLDM_FWUP_VENDOR_DEFINED,
           std::make_tuple("APSKU",
                           std::vector<uint8_t>{0x01, 0x02, 0x03, 0x04})}},
         {0},
         {}},
        // UUID+SKU not found in descriptor map
        {1,
         {0},
         "VersionNoMatch",
         {{PLDM_FWUP_UUID,
           std::vector<uint8_t>{0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                0x00}},
          {PLDM_FWUP_VENDOR_DEFINED,
           std::make_tuple("APSKU",
                           std::vector<uint8_t>{0x01, 0x02, 0x03, 0x04})}},
         {0},
         {}},
        // Matching descriptors but invalid applicable components
        {1,
         {},
         "VersionEmptyApplicable",
         {{PLDM_FWUP_UUID,
           std::vector<uint8_t>{0x76, 0x91, 0x0D, 0xFA, 0x1E, 0x4C, 0x11, 0xED,
                                0x86, 0x1D, 0x02, 0x42, 0xAC, 0x12, 0x00,
                                0x02}},
          {PLDM_FWUP_VENDOR_DEFINED,
           std::make_tuple("APSKU",
                           std::vector<uint8_t>{0x01, 0x02, 0x03, 0x04})}},
         {},
         {}}};
    ComponentImageInfos compImageInfos{
        {10, 100, 0xFFFFFFFF, 0, 0, 0, 4, "VersionString2"}};
    size_t result = syncExtractOtherDevicePkgs(
        otherDeviceUpdateManager, fwDeviceIDRecords, compImageInfos);

    EXPECT_EQ(result, 0);
}

TEST_F(OtherDeviceUpdateManagerTest,
       onActivationChangedMsgActiveWithTargetMismatchOmitsComponentName)
{
    std::vector<sdbusplus::object_path> targets{sdbusplus::object_path(
        "/xyz/openbmc_project/software/other/not_matching_target")};
    auto& otherDeviceUpdateManager = ownedOtherDeviceUpdateManager(targets);
    const std::string objPath = "/xyz/openbmc_project/software/other/entry6";
    const std::string uuid = "UUID_ENTRY6";

    auto tracked = std::make_unique<OtherDeviceUpdateActivation>();
    tracked->uuid = uuid;
    tracked->activationState = Server::Activation::Activations::Ready;
    otherDeviceUpdateManager.otherDevices[objPath] = std::move(tracked);
    otherDeviceUpdateManager.uuidMappings.try_emplace(uuid);

    updateManager.deviceUpdaterMap.emplace(0x1, nullptr);
    updateManager.totalNumComponentUpdates = 2;
    updateManager.compUpdateCompletedCount = 0;
    updateManager.listCompNames.clear();

    pldm::dbus::PropertyMap properties;
    properties.emplace(
        "Activation",
        std::string("xyz.openbmc_project.Software.Activation.Activations."
                    "Active"));

    auto rawBus = sdbusplus::bus::new_default();
    auto msg = rawBus.new_method_call("org.test", objPath.c_str(),
                                      "org.test.Interface", "Method");
    msg.append(std::string(Server::Activation::interface), properties);
    sealAndRewind(msg);

    otherDeviceUpdateManager.onActivationChangedMsg(msg);
    EXPECT_TRUE(updateManager.otherDeviceCompleted.contains(uuid));
    EXPECT_TRUE(updateManager.listCompNames.empty());
}

TEST_F(OtherDeviceUpdateManagerTest,
       onActivationChangedMsgFailedMarksOtherDeviceFailure)
{
    auto& otherDeviceUpdateManager = ownedOtherDeviceUpdateManager();
    const std::string objPath = "/xyz/openbmc_project/software/other/entry7";
    const std::string uuid = "UUID_ENTRY7";

    auto tracked = std::make_unique<OtherDeviceUpdateActivation>();
    tracked->uuid = uuid;
    tracked->activationState = Server::Activation::Activations::Ready;
    otherDeviceUpdateManager.otherDevices[objPath] = std::move(tracked);

    updateManager.deviceUpdaterMap.emplace(0x2, nullptr);
    updateManager.totalNumComponentUpdates = 2;
    updateManager.compUpdateCompletedCount = 0;

    pldm::dbus::PropertyMap properties;
    properties.emplace(
        "Activation",
        std::string("xyz.openbmc_project.Software.Activation.Activations."
                    "Failed"));

    auto rawBus = sdbusplus::bus::new_default();
    auto msg = rawBus.new_method_call("org.test", objPath.c_str(),
                                      "org.test.Interface", "Method");
    msg.append(std::string(Server::Activation::interface), properties);
    sealAndRewind(msg);

    otherDeviceUpdateManager.onActivationChangedMsg(msg);
    EXPECT_TRUE(updateManager.otherDeviceCompleted.contains(uuid));
    EXPECT_FALSE(updateManager.otherDeviceCompleted[uuid]);
}

TEST_F(OtherDeviceUpdateManagerTest,
       extractOtherDevicePkgsSingleDeadComponentIsSkippedNotFailed)
{
    mockItemUpdater("/xyz/openbmc_project/software/other/skip_dead",
                    "com.nvidia.Item", "11223344556677889900AABBCCDDEEFF", 180);
    OtherDeviceUpdateManager otherDeviceUpdateManager(busMock, &updateManager,
                                                      updatePolicyTargets);

    FirmwareDeviceIDRecords fwDeviceIDRecords{
        {1,
         {0},
         "VersionDead",
         {{PLDM_FWUP_UUID,
           std::vector<uint8_t>{0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
                                0x99, 0x00, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE,
                                0xFF}},
          {PLDM_FWUP_VENDOR_DEFINED,
           std::make_tuple("APSKU",
                           std::vector<uint8_t>{0x01, 0x02, 0x03, 0x04})}},
         {0},
         {}}};
    ComponentImageInfos compImageInfos{
        {10, deadComponent, 0xFFFFFFFF, 0, 0, 0, 4, "DeadVersion"}};
    size_t result = syncExtractOtherDevicePkgs(
        otherDeviceUpdateManager, fwDeviceIDRecords, compImageInfos);

    EXPECT_EQ(result, 0);
    EXPECT_TRUE(otherDeviceUpdateManager.uuidMappings.empty());
}

TEST_F(OtherDeviceUpdateManagerTest,
       onActivationChangedIgnoresNonStringActivationValue)
{
    OtherDeviceUpdateManager otherDeviceUpdateManager(busMock, &updateManager,
                                                      updatePolicyTargets);
    const std::string objPath =
        "/xyz/openbmc_project/software/other/non_string_activation";
    auto tracked = std::make_unique<OtherDeviceUpdateActivation>();
    tracked->activationState = Server::Activation::Activations::Ready;
    otherDeviceUpdateManager.otherDevices[objPath] = std::move(tracked);

    pldm::dbus::PropertyMap properties;
    properties.emplace("Activation", true);

    EXPECT_NO_THROW({
        otherDeviceUpdateManager.onActivationChanged(objPath, properties);
    });
    EXPECT_EQ(otherDeviceUpdateManager.otherDevices[objPath]->activationState,
              Server::Activation::Activations::Ready);
}

TEST_F(OtherDeviceUpdateManagerTest,
       fetchDescriptorsFromPackageIgnoresNonApskuVendorDescriptor)
{
    OtherDeviceUpdateManager otherDeviceUpdateManager(busMock, &updateManager,
                                                      updatePolicyTargets);

    FirmwareDeviceIDRecord fwDeviceIDRecord = {
        1,
        {0x00},
        "VersionString2",
        {{PLDM_FWUP_UUID,
          std::vector<uint8_t>{0x16, 0x20, 0x23, 0xC9, 0x3E, 0xC5, 0x41, 0x15,
                               0x95, 0xF4, 0x48, 0x70, 0x1D, 0x49, 0xD6, 0x75}},
         {PLDM_FWUP_VENDOR_DEFINED,
          std::make_tuple("BOARDID",
                          std::vector<uint8_t>{0x01, 0x02, 0x03, 0x04})}},
        {},
        {}};

    auto result =
        otherDeviceUpdateManager.fetchDescriptorsFromPackage(fwDeviceIDRecord);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->first, "162023C93EC5411595F448701D49D675");
    EXPECT_TRUE(result->second.empty());
}

TEST_F(OtherDeviceUpdateManagerTest,
       onActivationChangedMsgActiveWithMatchingTargetIncludesComponentName)
{
    std::vector<sdbusplus::object_path> targets{sdbusplus::object_path(
        "/xyz/openbmc_project/software/other/entry_match_suffix")};
    auto& otherDeviceUpdateManager = ownedOtherDeviceUpdateManager(targets);
    const std::string objPath =
        "/xyz/openbmc_project/software/other/entry_match";
    const std::string uuid = "UUID_ENTRY_MATCH";

    auto tracked = std::make_unique<OtherDeviceUpdateActivation>();
    tracked->uuid = uuid;
    tracked->activationState = Server::Activation::Activations::Ready;
    otherDeviceUpdateManager.otherDevices[objPath] = std::move(tracked);
    otherDeviceUpdateManager.uuidMappings.try_emplace(uuid);

    updateManager.deviceUpdaterMap.emplace(0x1, nullptr);
    updateManager.totalNumComponentUpdates = 2;
    updateManager.compUpdateCompletedCount = 0;
    updateManager.listCompNames.clear();

    pldm::dbus::PropertyMap properties;
    properties.emplace(
        "Activation",
        std::string("xyz.openbmc_project.Software.Activation.Activations."
                    "Active"));
    auto rawBus = sdbusplus::bus::new_default();
    auto msg = rawBus.new_method_call("org.test", objPath.c_str(),
                                      "org.test.Interface", "Method");
    msg.append(std::string(Server::Activation::interface), properties);
    sealAndRewind(msg);

    otherDeviceUpdateManager.onActivationChangedMsg(msg);
    EXPECT_TRUE(updateManager.otherDeviceCompleted.contains(uuid));
    EXPECT_TRUE(updateManager.otherDeviceCompleted[uuid]);
    EXPECT_NE(updateManager.listCompNames.find("entry_match"),
              std::string::npos);
}

TEST_F(OtherDeviceUpdateManagerTest,
       onActivationChangedMsgActivatingDoesNotMarkCompletion)
{
    auto& otherDeviceUpdateManager = ownedOtherDeviceUpdateManager();
    const std::string objPath =
        "/xyz/openbmc_project/software/other/entry_activating";
    const std::string uuid = "UUID_ENTRY_ACTIVATING";

    auto tracked = std::make_unique<OtherDeviceUpdateActivation>();
    tracked->uuid = uuid;
    tracked->activationState = Server::Activation::Activations::Ready;
    otherDeviceUpdateManager.otherDevices[objPath] = std::move(tracked);

    pldm::dbus::PropertyMap properties;
    properties.emplace(
        "Activation",
        std::string("xyz.openbmc_project.Software.Activation.Activations."
                    "Activating"));
    auto rawBus = sdbusplus::bus::new_default();
    auto msg = rawBus.new_method_call("org.test", objPath.c_str(),
                                      "org.test.Interface", "Method");
    msg.append(std::string(Server::Activation::interface), properties);
    sealAndRewind(msg);

    otherDeviceUpdateManager.onActivationChangedMsg(msg);
    EXPECT_FALSE(updateManager.otherDeviceCompleted.contains(uuid));
}

TEST_F(OtherDeviceUpdateManagerTest,
       fetchDescriptorsFromPackageHandlesEmptyUuidBytes)
{
    OtherDeviceUpdateManager otherDeviceUpdateManager(busMock, &updateManager,
                                                      updatePolicyTargets);

    FirmwareDeviceIDRecord fwDeviceIDRecord = {
        1,
        {0x00},
        "VersionString2",
        {{PLDM_FWUP_UUID, std::vector<uint8_t>{}}},
        {},
        {}};

    auto result =
        otherDeviceUpdateManager.fetchDescriptorsFromPackage(fwDeviceIDRecord);
    ASSERT_TRUE(result.has_value());
    EXPECT_TRUE(result->first.empty());
}

TEST_F(OtherDeviceUpdateManagerTest,
       fetchDescriptorsFromPackageThrowsOnInvalidVendorDescriptorVariant)
{
    OtherDeviceUpdateManager otherDeviceUpdateManager(busMock, &updateManager,
                                                      updatePolicyTargets);

    FirmwareDeviceIDRecord fwDeviceIDRecord = {
        1,
        {0x00},
        "VersionString2",
        {{PLDM_FWUP_VENDOR_DEFINED, std::vector<uint8_t>{0x01, 0x02, 0x03}}},
        {},
        {}};

    EXPECT_THROW(
        {
            otherDeviceUpdateManager.fetchDescriptorsFromPackage(
                fwDeviceIDRecord);
        },
        std::bad_variant_access);
}
