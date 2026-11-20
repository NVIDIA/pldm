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

#include <sdbusplus/timer.hpp>
#include <xyz/openbmc_project/Software/Activation/server.hpp>

namespace pldm
{
namespace fw_update
{

namespace MatchRules = sdbusplus::bus::match::rules;
namespace Server = sdbusplus::xyz::openbmc_project::Software::server;
class UpdateManager;
class OtherDeviceUpdateManager;
const std::string InstallTokenUUID = "76910DFA1E4C11ED861D0242AC120002";
const std::string EraseTokenUUID = "76910DFA1E4C11ED861D0242AE52A53E";
const std::string transferFailedResolution =
    "Debug Token Service is not ready, retry the firmware update operation "
    "after the management controller is ready. If the issue still persists"
    " reset the baseboard.";

/**
 * @brief Debug Token implementation in pldm for token installation and erase
 */
class DebugToken
{
  public:
    /**
     * @brief Timeout for debug token install or erase operation
     *
     */
    auto static constexpr debugTokenTimeout = std::chrono::seconds(60);

    DebugToken() = delete;
    DebugToken(const DebugToken&) = delete;
    DebugToken(DebugToken&&) = delete;
    DebugToken& operator=(const DebugToken&) = delete;
    DebugToken& operator=(DebugToken&&) = delete;

    /**
     * @brief Debug token object for install or erase token
     *
     * @param[in] bus - sdbusplus referance
     * @param[in] updateManager - update manager reference
     */
    explicit DebugToken(sdbusplus::bus_t& bus, UpdateManager* updateManager) :
        updateManager(updateManager), bus(bus), tokenStatus(false)
    {}

    /**
     * @brief Installs the debug token of the package, or erases the
     *        installed one if it has none, then starts the other updates.
     */
    void startTokenUpdate(const FirmwareDeviceIDRecords& fwDeviceIDRecords,
                          const ComponentImageInfos& componentImageInfos,
                          int packageFd,
                          const OtherDeviceUpdateManager& otherDevices);

    /**
     * @brief Checks if the debug token component is present
     *
     */
    bool isDebugTokenComponentPresent() const
    {
        return installToken;
    }

  private:
    UpdateManager* updateManager;
    /* install or erase token path */
    std::string tokenPath;
    /* debug token install or erase version */
    std::string tokenVersion;
    /**
     * @brief Dbus object referance
     *
     */
    sdbusplus::bus_t& bus;

    /**
     * @brief matcher rule to check for activation dbus object change
     *
     */
    std::vector<sdbusplus::bus::match_t> activationMatches;

    /**
     * @brief Timer for debug token install or erase
     *
     */
    std::unique_ptr<sdbusplus::Timer> timer;

    /* contains install or erase completion status */
    bool tokenStatus;

    bool installToken = false;

    /**
     * @brief Async call to monitor the activate change in D-Bus
     *
     * @param[in] msg - msg
     */
    void onActivationChangedMsg(sdbusplus::message::message& msg);

    /**
     * @brief Timer for debug token install or erase timeout
     *
     * @param[in] - expiry time
     */
    void startTimer(auto timerExpiryTime);

    void activationFailed(const char* reason);

    /**
     * @brief triggers pldm and non-pldm updates
     *
     */
    void startUpdate();

    std::shared_ptr<bool> aliveFlag = std::make_shared<bool>(true);
};

} // namespace fw_update
} // namespace pldm
