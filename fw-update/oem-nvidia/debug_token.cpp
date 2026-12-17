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

#include <boost/uuid/uuid.hpp>
#include <boost/uuid/uuid_generators.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <phosphor-logging/lg2.hpp>
#include <xyz/openbmc_project/Common/FilePath/server.hpp>
#include <xyz/openbmc_project/Common/UUID/server.hpp>
#include <xyz/openbmc_project/Common/error.hpp>

#include <filesystem>
#include <fstream>
#include <map>
#include <tuple>

namespace pldm
{
namespace fw_update
{
namespace MatchRules = sdbusplus::bus::match::rules;

pldm::utils::DBusHandlerInterface& DebugToken::defaultDbusHandler()
{
    static pldm::utils::DBusHandler handler;
    return handler;
}

bool DebugToken::activate()
{
    bool activationStatus = true;

    pldm::utils::DBusMapping dbusMapping{
        tokenPath, Server::Activation::interface, "RequestedActivation",
        "string"};
    info("Activating : OBJPATH={OBJPATH}", "OBJPATH", tokenPath);
    try
    {
        dbusHandler.setDbusProperty(dbusMapping,
                                    std::string(Server::Activation::interface) +
                                        ".RequestedActivations.Active");
    }
    catch (const std::exception& e)
    {
        activationMatches.clear();
        error("Failed to set resource RequestedActivation: OBJPATH={OBJPATH}",
              "OBJPATH", tokenPath, "ERROR", e);

        auto componentName = std::filesystem::path(tokenPath).filename();
        if (componentName == "Debug_Token_Erase")
        {
            auto eraseResolution =
                "No action required. If there are other"
                " component failures in task, retry the firmware update"
                " operation and if issue still persists reset the baseboard.";
            createLogEntry(debugTokenEraseFailed, componentName,
                           "Operation timed out.", eraseResolution);
        }
        else
        {
            createLogEntry(transferFailed, componentName, tokenVersion,
                           transferFailedResolution);
        }
        activationStatus = false;
    }
    return activationStatus;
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
            activationString = std::get<std::string>(prop->second);
        }
        if (activationString.has_value())
        {
            activationState = Server::Activation::convertActivationsFromString(
                *activationString);
        }
        if (activationState == Server::Activation::Activations::Active ||
            activationState == Server::Activation::Activations::Failed)
        {
            startUpdate();
            tokenStatus = true;
        }
    }
}

void DebugToken::updateDebugToken(
    const FirmwareDeviceIDRecords& fwDeviceIDRecords,
    const ComponentImageInfos& componentImageInfos, std::istream& package)
{
    installToken = false;
    interfaceAddedMatch.reset();
    bool installTokenInPackage = false;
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
                std::string filepath = "";
                std::string objPath;
                std::tie(filepath, objPath) = getFilePath(uuid);
                if (filepath.empty() || objPath.empty())
                {
                    continue;
                }
                info("Got filepath for install token. FILEPATH={FILEPATH}",
                     "FILEPATH", filepath);
                package.seekg(
                    std::get<5>(componentImageInfo)); // SEEK to image offset
                std::vector<uint8_t> buffer(std::get<6>(componentImageInfo));
                package.read(reinterpret_cast<char*>(buffer.data()),
                             buffer.size());

                filepath += "/" + boost::uuids::to_string(
                                      boost::uuids::random_generator()())
                                      .substr(0, 8);
                info(
                    "Extracting to filepath: VERSION={VERSION}, FILEPATH={FILEPATH}",
                    "VERSION", version, "FILEPATH", filepath);
                // Arm the watch before the write, or re-publish is missed.
                tokenPath = objPath;
                try
                {
                    watchTokenInterfaceAdded();
                }
                catch (const std::exception& e)
                {
                    error("Failed to watch for token object: {ERROR}", "ERROR",
                          e.what());
                    startUpdate();
                    return;
                }
                std::ofstream outfile(filepath, std::ofstream::binary);
                outfile.write(reinterpret_cast<const char*>(&buffer[0]),
                              buffer.size() *
                                  sizeof(uint8_t)); // Write to image offset
                outfile.close();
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
        // Only the object path matters here; the erase branch never uses the
        // directory. getFilePath() derives it with parent_path(), which is
        // empty for a Path with no directory component, so testing it would
        // reject an erase object that resolved successfully.
        const auto objPath = getFilePath(EraseTokenUUID).second;
        if (objPath.empty())
        {
            error("Cannot erase debug token: no D-Bus object for UUID={UUID}",
                  "UUID", EraseTokenUUID);
            createLogEntry(debugTokenEraseFailed, "Debug_Token_Erase",
                           "Debug token service is not ready.",
                           transferFailedResolution);
            startUpdate();
            return;
        }
        tokenPath = objPath;
        tokenVersion = eraseTokenVersion;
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
        /* emplace_back function will call constructor of
        std::vector<sdbusplus::bus::match_t>, which in some cases throws
        an exception. For example, when tokenpath is empty, the generated match
        rule is invalid and causes an exception when creating match_t */
        error(
            "Failed to create match_t for interface {FAILED_MATCH} and token path {TOKENPATH} with error: {ERROR}",
            "FAILED_MATCH", Server::Activation::interface, "TOKENPATH",
            tokenPath, "ERROR", e.what());
        interfaceAddedMatch.reset();
        startUpdate();
        return;
    }

    try
    {
        activationMatches.emplace_back(
            bus,
            MatchRules::propertiesChanged(
                tokenPath, Server::ActivationProgress::interface),
            std::bind(&DebugToken::onActivationChangedMsg, this,
                      std::placeholders::_1));
    }
    catch (const std::exception& e)
    {
        /* Catch potential exception like the previous emplace_back call */
        error(
            "Failed to create match_t for interface {FAILED_MATCH} and token path {TOKENPATH} with error: {ERROR}",
            "FAILED_MATCH", Server::ActivationProgress::interface, "TOKENPATH",
            tokenPath, "ERROR", e.what());
        interfaceAddedMatch.reset();
        startUpdate();
        return;
    }

    if (!installToken)
    {
        // Erase writes no image, so no re-publish comes; failure is final.
        setVersion();
        if (!activate())
        {
            error("Activation failed for debug token");
            startUpdate();
            return;
        }
        startTimer(debugTokenTimeout);
        return;
    }

    // onTokenInterfaceAdded() activates once the object is re-published.
    startTimer(debugTokenTimeout);
}

void DebugToken::watchTokenInterfaceAdded()
{
    interfaceAddedMatch = std::make_unique<sdbusplus::bus::match_t>(
        bus, MatchRules::interfacesAdded("/xyz/openbmc_project/software/other"),
        std::bind(&DebugToken::onTokenInterfaceAdded, this,
                  std::placeholders::_1));
}

void DebugToken::onTokenInterfaceAdded(sdbusplus::message::message& msg)
{
    if (interfaceAddedMatch == nullptr)
    {
        return;
    }

    sdbusplus::message::object_path objPath;
    pldm::dbus::InterfaceMap interfaces;
    msg.read(objPath, interfaces);
    if (std::string(objPath) != tokenPath)
    {
        return;
    }

    interfaceAddedMatch.reset();
    info("Debug token object republished: OBJPATH={OBJPATH}", "OBJPATH",
         tokenPath);
    setVersion();
    if (!activate())
    {
        error("Activation failed for debug token");
        // Terminal, so the timer must not log the same failure again.
        tokenStatus = true;
        startUpdate();
    }
}

std::pair<std::string, std::string> DebugToken::getFilePath(
    const std::string& uuid)
{
    std::vector<std::string> paths;
    getValidPaths(paths);
    for (auto& obj : paths)
    {
        try
        {
            auto u = std::get<std::string>(dbusHandler.getDbusPropertyVariant(
                obj.c_str(), "UUID",
                sdbusplus::xyz::openbmc_project::Common::server::UUID::
                    interface));
            if (u != "")
            {
                transform(u.begin(), u.end(), u.begin(), ::toupper);
                if (u == uuid)
                {
                    try
                    {
                        auto p = std::get<std::string>(
                            dbusHandler.getDbusPropertyVariant(
                                obj.c_str(), "Path",
                                sdbusplus::xyz::openbmc_project::Common::
                                    server::FilePath::interface));
                        if (p != "")
                        {
                            return {std::filesystem::path(p).parent_path(),
                                    obj};
                        }
                    }
                    catch (const std::exception& e)
                    {
                        error(
                            "Failed to get D-Bus property 'Path': OBJ={OBJ} ERROR={ERROR}",
                            "OBJ", obj, "ERROR", e);
                    }
                }
            }
        }
        catch (const std::exception& e)
        {
            error(
                "Failed to get D-Bus property 'UUID': OBJ={OBJ} ERROR={ERROR}",
                "OBJ", obj, "ERROR", e);
        }
    }
    error("No debug token object for UUID={UUID}, searched {PATHCOUNT} path(s)",
          "UUID", uuid, "PATHCOUNT", paths.size());
    return {};
}

void DebugToken::getValidPaths(std::vector<std::string>& paths)
{
    try
    {
        paths = dbusHandler.getSubTreePaths(
            "/xyz/openbmc_project/software/other", 0,
            std::vector<std::string>{sdbusplus::xyz::openbmc_project::Common::
                                         server::UUID::interface});
    }
    catch (const std::exception& e)
    {
        error(
            "Failed to get software D-Bus objects implementing UUID interface, ERROR={ERROR}",
            "ERROR", e);
    }
}

void DebugToken::startTimer(auto timerExpiryTime)
{
    timer = std::make_unique<sdbusplus::Timer>([this]() {
        if (!tokenStatus)
        {
            activationMatches.clear();
            interfaceAddedMatch.reset();
            auto componentName = std::filesystem::path(tokenPath).filename();
            if (componentName == "Debug_Token_Erase")
            {
                auto eraseMessage = "Operation timed out.";
                auto eraseResolution =
                    "No action required. If there are other"
                    " component failures in task, retry the firmware update"
                    " operation and if issue still persists reset the baseboard.";
                createLogEntry(debugTokenEraseFailed, componentName,
                               eraseMessage, eraseResolution);
            }
            else
            {
                createLogEntry(transferFailed, componentName, tokenVersion,
                               transferFailedResolution);
            }
            error("Activation Timer expired for install debug token");
            startUpdate();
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

void DebugToken::setVersion()
{
    pldm::utils::DBusMapping dbusMapping{
        tokenPath, "xyz.openbmc_project.Software.ExtendedVersion",
        "ExtendedVersion", "string"};
    try
    {
        dbusHandler.setDbusProperty(dbusMapping, tokenVersion);
    }
    catch (const sdbusplus::exception::SdBusError& e)
    {
        error("Failed to set extended version.", "ERROR", e);
    }
}

} // namespace fw_update
} // namespace pldm
