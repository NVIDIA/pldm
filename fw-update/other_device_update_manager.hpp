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
#pragma once

#include "common/types.hpp"
#include "common/utils.hpp"

#include <exec/task.hpp>
#include <xyz/openbmc_project/Software/Activation/server.hpp>

#include <set>
#include <unordered_map>

namespace pldm
{

namespace fw_update
{

namespace MatchRules = sdbusplus::bus::match::rules;

namespace Server = sdbusplus::xyz::openbmc_project::Software::server;

/* dead component identifier*/
const uint16_t deadComponent = 0xDEAD;

/**
 * @brief Other device activation information used for storing the activation
 *        state of each of the non-pldm updates currently occuring. Mirrors
 *        the dbus state.
 *
 */
struct OtherDeviceUpdateActivation
{
    std::string uuid;
    Server::Activation::Activations activationState;
    /** @brief UpdaterType is Recovery: not reported as awaiting activation */
    bool isRecovery = false;
};

constexpr const uint8_t forceUpdateBit =
    0; // force update bit in component option

class UpdateManager;

/**
 * @brief Other Device manager
 *          Following are the funtionalities
 *          1) process pldm pkg and match it to the item updaters
 *          2) activate image
 *          3) Give progress state of the each of the other device
 */
class OtherDeviceUpdateManager
{
  public:
    OtherDeviceUpdateManager() = delete;
    OtherDeviceUpdateManager(const OtherDeviceUpdateManager&) = delete;
    OtherDeviceUpdateManager(OtherDeviceUpdateManager&&) = delete;
    OtherDeviceUpdateManager& operator=(const OtherDeviceUpdateManager&) =
        delete;
    OtherDeviceUpdateManager& operator=(OtherDeviceUpdateManager&&) = delete;

    /**
     * @brief Construct a new Other Device Update Manager object
     *
     * @param bus sdbusplus referance
     */
    explicit OtherDeviceUpdateManager(
        sdbusplus::bus_t& bus, UpdateManager* upMan,
        std::vector<sdbusplus::object_path> targets,
        pldm::utils::DBusHandlerInterface& dbusHandler = defaultDbusHandler()) :
        updateManager(upMan), dbusHandler(dbusHandler), validTargetCount(0),
        bus(bus), targets(targets)
    {
        /* cache number of valid targets */
        updateValidTargets();
    }

    /**
     * @brief Activates all other devices
     */
    void activate(int packageFd);

    /**
     * @brief Async call to monitor the activate change in d-bus
     *
     * @param msg msg
     */
    void onActivationChangedMsg(sdbusplus::message::message& msg);

    /**
     * @brief parser activation message
     *
     * @param objPath path of the activation object
     * @param properties propertis of the activation object
     */
    void onActivationChanged(const std::string& objPath,
                             const pldm::dbus::PropertyMap& properties);

    /**
     * @brief Matches the pldm image records to the item updaters to start
     * with StartUpdate. Drives D-Bus property reads asynchronously.
     *
     * @param fwDeviceIDRecords - Device records
     * @param componentImageInfos - Image info like offset, size
     * @return exec::task yielding the number of other device images
     */
    exec::task<size_t> extractOtherDevicePkgs(
        const FirmwareDeviceIDRecords& fwDeviceIDRecords,
        const ComponentImageInfos& componentImageInfos);

    /**
     * @brief Get the Number Of Processed Images object
     *
     * @return int
     */
    int getNumberOfProcessedImages();

    /**
     * @brief Get the number of valid UUIDs for non-pldm updates
     *
     * @return count of valid targets
     *
     */
    size_t getValidTargets(void);

    bool noTargetedUpdateStarted() const;

    /**
     * @brief Return the cached max UpdateTimeout (seconds) advertised by the
     *        Item Updaters processing the current package. The cache is folded
     *        in extractOtherDevicePkgs(), so this getter never blocks.
     *
     * @return 0 if no Item Updater publishes the property; caller falls
     *         back to FIRMWARE_UPDATE_TIME.
     */
    uint64_t getMaxItemUpdaterTimeoutSec() const;

  private:
    friend class DebugToken;
    static pldm::utils::DBusHandlerInterface& defaultDbusHandler();

    /**
     * @brief This method queries all valid D-Bus paths for software objects,
     * extracts the UUID and SKU properties, and stores them along with the
     * corresponding service and D-Bus object path in the
     * otherDeviceDescriptorMap.
     *
     */
    exec::task<void> buildDeviceDescriptorMap();

    /**
     * @brief updates the valid target count.
     *
     * TODO: This is the only remaining synchronous D-Bus read in this class.
     * Its caller (processPackageDataDefer) is not a coroutine and inspects
     * getValidTargets() synchronously immediately after construction, so
     * converting it requires restructuring processPackageDataDefer. Tracked
     * separately.
     */
    void updateValidTargets(void);

    /**
     * @brief Fetches UUID and SKU from the package
     *
     * @param fwDeviceIDRecord - Firmware Record of the current image
     * @return pair of UUID and SKU. If SKU descriptor not present in package,
     * SKU is empty. Returns std::nullopt if SKU descriptor is present but
     * corrupted.
     */
    std::optional<std::pair<UUID, SKU>> fetchDescriptorsFromPackage(
        const FirmwareDeviceIDRecord& fwDeviceIDRecord);

    UpdateManager* updateManager;
    pldm::utils::DBusHandlerInterface& dbusHandler;

    /**
     * @brief Cache of the valid targets for non-pldm updates
     *
     */
    size_t validTargetCount;

    bool updateStarted = false;

    uint64_t maxItemUpdaterTimeoutCacheSec{0};

    /**
     * @brief D-Bus object referance
     *
     */
    sdbusplus::bus_t& bus;

    /**
     * @brief Map conatining sw dbus object state
     *
     */
    std::unordered_map<std::string,
                       std::unique_ptr<OtherDeviceUpdateActivation>>
        otherDevices;

    /**
     * @brief Map used to store the association between a device's UUID and SKU
     * and its item updater service and D-Bus object path.
     *
     */
    std::map<std::pair<UUID, SKU>, std::pair<std::string, std::string>>
        otherDeviceDescriptorMap;

    /** @brief Recovery Item Updater paths from buildDeviceDescriptorMap() */
    std::set<std::string> recoveryUpdaterPaths;

    /**
     * @brief matcher rule to check for activation dbus object change
     *
     */
    std::vector<sdbusplus::bus::match_t> activationMatches;

    /**
     * @brief map to match uuid to its item updater service and object path
     *
     */
    std::unordered_map<std::string, std::pair<std::string, std::string>>
        uuidMappings;
    std::vector<sdbusplus::object_path> targets;

    /** @brief Liveness sentinel for async callbacks. Captured as weak_ptr;
     *  expires when this object is destroyed, gating safe use of `this`.
     *  MUST remain the last data member so it is destroyed first, ensuring
     *  any in-flight callbacks see the weak_ptr as expired before the rest
     *  of the object is torn down. */
    std::shared_ptr<bool> aliveFlag = std::make_shared<bool>(true);
};

} // namespace fw_update

} // namespace pldm
