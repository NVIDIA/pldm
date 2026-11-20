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

#include "debug_token.hpp"

#include "libpldm/firmware_update.h"

#include "../activation.hpp"
#include "../dbusutil.hpp"
#include "../update_manager.hpp"
#include "common/types.hpp"
#include "common/utils.hpp"

#include <phosphor-logging/lg2.hpp>
#include <xyz/openbmc_project/Common/error.hpp>

#include <filesystem>
#include <map>
#include <tuple>

namespace pldm
{
namespace fw_update
{

void DebugToken::activationFailed(const char* reason)
{
    auto componentName = std::filesystem::path(tokenPath).filename();
    if (componentName == "Debug_Token_Erase")
    {
        auto eraseResolution =
            "No action required. If there are other"
            " component failures in task, retry the firmware"
            " update operation and if issue still persists"
            " reset the baseboard.";
        createLogEntry(debugTokenEraseFailed, componentName, reason,
                       eraseResolution);
    }
    else
    {
        createLogEntry(transferFailed, componentName, tokenVersion,
                       transferFailedResolution);
    }
    if (!tokenStatus)
    {
        tokenStatus = true;
        activationMatches.clear();
        startUpdate();
    }
}

void DebugToken::onActivationChangedMsg(sdbusplus::message::message& msg)
{
    using Interface = std::string;
    Interface interface;
    pldm::dbus::PropertyMap properties;
    Server::Activation::Activations activationState =
        Server::Activation::Activations::NotReady;
    std::optional<std::string> activationString;
    std::string objPath = msg.get_path();

    if (objPath == tokenPath)
    {
        msg.read(interface, properties);
        auto prop = properties.find("Activation");
        if (prop != properties.end())
        {
            if (const auto* p = std::get_if<std::string>(&prop->second))
            {
                activationString = *p;
            }
        }
        if (activationString.has_value())
        {
            activationState = Server::Activation::convertActivationsFromString(
                *activationString);
        }
        if (activationState == Server::Activation::Activations::Active ||
            activationState == Server::Activation::Activations::Failed)
        {
            if (tokenStatus)
            {
                return;
            }
            tokenStatus = true;
            activationMatches.clear();
            startUpdate();
        }
    }
}

void DebugToken::startTokenUpdate(
    const FirmwareDeviceIDRecords& fwDeviceIDRecords,
    const ComponentImageInfos& componentImageInfos, int packageFd,
    const OtherDeviceUpdateManager& otherDevices)
{
    installToken = false;
    bool installTokenInPackage = false;
    const auto& descriptors = otherDevices.otherDeviceDescriptorMap;
    std::string service;
    for (size_t index = 0; index < fwDeviceIDRecords.size(); ++index)
    {
        const auto& fwDeviceIDRecord = fwDeviceIDRecords[index];
        const auto& deviceIDDescriptors =
            std::get<Descriptors>(fwDeviceIDRecord);
        for (auto& it : deviceIDDescriptors) // For each Descriptors
        {
            if (it.first == PLDM_FWUP_UUID)  // Check UUID
            {
                std::ostringstream tempStream;
                for (int byte : std::get<0>(it.second))
                {
                    tempStream << std::setfill('0') << std::setw(2) << std::hex
                               << byte;
                }

                std::string uuid = tempStream.str(); // Extract UUID
                using namespace std;
                transform(uuid.begin(), uuid.end(), uuid.begin(), ::toupper);
                if (uuid != InstallTokenUUID)
                {
                    continue; // no matching uuid skip to next uuid
                }
                const auto& applicableCompVec =
                    std::get<ApplicableComponents>(fwDeviceIDRecord);
                if (applicableCompVec.size() == 0)
                {
                    error("Invalid applicable components");
                    continue;
                }
                const auto& componentImageInfo =
                    componentImageInfos[applicableCompVec[0]];
                if (std::get<static_cast<size_t>(
                        ComponentImageInfoPos::CompIdentifierPos)>(
                        componentImageInfo) != deadComponent)
                {
                    continue;
                }
                // The package carries an install token for us. Remember that
                // independently of whether its object resolves, so that a
                // failed lookup is not mistaken for "no install token" below.
                installTokenInPackage = true;
                const auto& version = std::get<static_cast<size_t>(
                    ComponentImageInfoPos::CompVersionPos)>(componentImageInfo);
                auto object = descriptors.find({uuid, ""});
                if (object == descriptors.end())
                {
                    continue;
                }
                std::tie(service, tokenPath) = object->second;
                installToken = true;
                tokenVersion = version;
            }
        }
    }
    if (!installToken && installTokenInPackage)
    {
        // An install token was requested but its object never resolved. Do
        // not fall through to the erase branch: that would silently erase a
        // token when the caller asked to install one.
        error("Cannot install debug token: no D-Bus object for UUID={UUID}",
              "UUID", InstallTokenUUID);
        startUpdate();
        return;
    }
    if (!installToken)
    {
        auto object = descriptors.find({EraseTokenUUID, ""});
        if (object == descriptors.end())
        {
            error("Cannot erase debug token: no D-Bus object for UUID={UUID}",
                  "UUID", EraseTokenUUID);
            createLogEntry(debugTokenEraseFailed, "Debug_Token_Erase",
                           "Debug token service is not ready.",
                           transferFailedResolution);
            startUpdate();
            return;
        }
        std::tie(service, tokenPath) = object->second;
    }

    try
    {
        activationMatches.emplace_back(
            bus,
            MatchRules::propertiesChanged(tokenPath,
                                          Server::Activation::interface),
            std::bind(&DebugToken::onActivationChangedMsg, this,
                      std::placeholders::_1));
    }
    catch (const std::exception& e)
    {
        error("Failed to create match_t for token path {TOKENPATH}: {ERROR}",
              "TOKENPATH", tokenPath, "ERROR", e.what());
        startUpdate();
        return;
    }

    std::weak_ptr<bool> weakAlive = aliveFlag;
    detail::getAsioConnection()->async_method_call(
        [this,
         weakAlive](boost::system::error_code ec, sdbusplus::message_t& msg) {
            if (ec && !weakAlive.expired() && !tokenStatus)
            {
                error("StartUpdate failed for {PATH}: {ERROR}", "PATH",
                      tokenPath, "ERROR",
                      msg.get_error() ? msg.get_error()->name : ec.message());
                activationFailed("Debug token service is not ready.");
            }
        },
        service, tokenPath, Server::Update::interface, "StartUpdate",
        sdbusplus::message::unix_fd(packageFd),
        Server::ApplyTime::RequestedApplyTimes::Immediate, false,
        std::vector<sdbusplus::object_path>{}, false);
    startTimer(debugTokenTimeout);
}

void DebugToken::startTimer(auto timerExpiryTime)
{
    timer = std::make_unique<sdbusplus::Timer>([this]() {
        if (!tokenStatus)
        {
            error("Activation Timer expired for install debug token");
            activationFailed("Operation timed out.");
        }
    });
    info("Starting Timer to allow install or erase debug token");
    timer->start(std::chrono::seconds(timerExpiryTime), false);
}

void DebugToken::startUpdate()
{
    updateManager->startPLDMUpdate();
    auto nonPLDMState = updateManager->startNonPLDMUpdate();
    if (nonPLDMState == software::Activation::Activations::Failed ||
        nonPLDMState == software::Activation::Activations::Active)
    {
        updateManager->publishFinalActivationStatus(nonPLDMState);
    }
}

} // namespace fw_update
} // namespace pldm
