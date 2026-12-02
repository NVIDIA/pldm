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

#include "other_device_update_manager.hpp"

#include "libpldm/firmware_update.h"

#include "common/types.hpp"
#include "common/utils.hpp"
#include "dbusutil.hpp"
#include "update_manager.hpp"

#include <com/nvidia/Software/UpdateTimeout/common.hpp>
#include <com/nvidia/Software/UpdaterType/common.hpp>
#include <phosphor-logging/lg2.hpp>
#include <xyz/openbmc_project/Common/UUID/server.hpp>
#include <xyz/openbmc_project/Inventory/Decorator/SKU/server.hpp>

#include <algorithm>
#include <filesystem>
#include <format>
#include <map>
#include <tuple>

namespace pldm
{

namespace fw_update
{

constexpr auto updateTimeoutInterface =
    sdbusplus::common::com::nvidia::software::UpdateTimeout::interface;
constexpr auto updateTimeoutProperty = sdbusplus::common::com::nvidia::
    software::UpdateTimeout::property_names::timeout;

using UpdaterType = sdbusplus::common::com::nvidia::software::UpdaterType;

pldm::utils::DBusHandlerInterface&
    OtherDeviceUpdateManager::defaultDbusHandler()
{
    static pldm::utils::DBusHandler handler;
    return handler;
}

void OtherDeviceUpdateManager::activate(int packageFd)
{
    std::weak_ptr<bool> weakAlive = aliveFlag;
    for (const auto& [uuid, target] : uuidMappings)
    {
        const auto& [service, path] = target;
        info("Activating : OBJPATH = {PATH}", "PATH", path);
        // Watch first: the updater may signal its end state before replying
        otherDevices[path] =
            std::make_unique<OtherDeviceUpdateActivation>(uuid);
        otherDevices[path]->isRecovery = recoveryUpdaterPaths.contains(path);
        activationMatches.emplace_back(
            bus,
            MatchRules::propertiesChanged(path, Server::Activation::interface),
            std::bind(&OtherDeviceUpdateManager::onActivationChangedMsg, this,
                      std::placeholders::_1));
        detail::getAsioConnection()->async_method_call(
            [this, weakAlive, uuid,
             path](boost::system::error_code ec, sdbusplus::message_t& msg) {
                if (!ec)
                {
                    return;
                }
                error("StartUpdate failed for {UUID}: {ERROR}", "UUID", uuid,
                      "ERROR",
                      msg.get_error() ? msg.get_error()->name : ec.message());
                std::string resolution = "Retry firmware update operation";
                std::string messageArg0 = "Firmware Update Service";
                std::string messageArg1 =
                    std::filesystem::path(path).filename().string() +
                    " firmware update failed";
                createLogEntry(resourceErrorDetected, messageArg0, messageArg1,
                               resolution);
                if (weakAlive.expired())
                {
                    return;
                }
                updateManager->updateOtherDeviceCompletion(uuid, false);
            },
            service, path, Server::Update::interface, "StartUpdate",
            sdbusplus::message::unix_fd(packageFd),
            updateManager->getRequestedApplyTime(), updateManager->forceUpdate,
            targets, false);
    }
}

void OtherDeviceUpdateManager::onActivationChangedMsg(
    sdbusplus::message::message& msg)
{
    using Interface = std::string;
    Interface interface;
    pldm::dbus::PropertyMap properties;
    std::string objPath = msg.get_path();

    msg.read(interface, properties);
    onActivationChanged(objPath, properties);

    if (otherDevices.find(objPath) != otherDevices.end())
    {
        if (otherDevices[objPath]->activationState ==
                Server::Activation::Activations::Active &&
            otherDevices[objPath]->isRecovery)
        {
            // Recovery resets the device: keep it out of AwaitToActivate.
            updateManager->updateOtherDeviceCompletion(
                otherDevices[objPath]->uuid, true);
        }
        else if (otherDevices[objPath]->activationState ==
                 Server::Activation::Activations::Active)
        {
            /*
             * Conditions to add awaitToActivate message for Non PLDM Components
             * in Summary Log: Condition 1: Targets vector is empty implying
             * that no target filtering is done. In this case, the Active state
             * is from an update to the component Condition 2: Check if any Non
             * PLDM components are part of the target filtering list.
             * */
            if (targets.empty() ||
                std::find_if(targets.begin(), targets.end(),
                             [&](const std::string& target) {
                                 const std::string targetBaseName =
                                     target.substr(target.rfind('/') + 1);
                                 const std::string objBaseName =
                                     objPath.substr(objPath.rfind('/') + 1);

                                 return (targetBaseName.find(objBaseName) !=
                                         std::string::npos);
                             }) != targets.end())
            {
                updateManager->updateOtherDeviceCompletion(
                    otherDevices[objPath]->uuid, true,
                    std::filesystem::path(objPath).filename());
            }
            else
            {
                updateManager->updateOtherDeviceCompletion(
                    otherDevices[objPath]->uuid, true);
            }
        }
        else if (otherDevices[objPath]->activationState ==
                 Server::Activation::Activations::Failed)
        {
            updateManager->updateOtherDeviceCompletion(
                otherDevices[objPath]->uuid, false);
        }
    }
}

void OtherDeviceUpdateManager::onActivationChanged(
    const std::string& objPath, const pldm::dbus::PropertyMap& properties)
{
    std::optional<std::string> activationString;
    auto prop = properties.find("Activation");
    if (prop != properties.end())
    {
        if (const auto* p = std::get_if<std::string>(&prop->second))
        {
            activationString = *p;
        }
    }
    if (otherDevices.find(objPath) != otherDevices.end())
    {
        if (activationString.has_value())
        {
            otherDevices[objPath]->activationState =
                Server::Activation::convertActivationsFromString(
                    *activationString);
            if (otherDevices[objPath]->activationState ==
                Server::Activation::Activations::Activating)
            {
                updateStarted = true;
            }
        }
    }
}

std::optional<std::pair<UUID, SKU>>
    OtherDeviceUpdateManager::fetchDescriptorsFromPackage(
        const FirmwareDeviceIDRecord& fwDeviceIDRecord)
{
    const auto& deviceIDDescriptors = std::get<Descriptors>(fwDeviceIDRecord);
    UUID uuid{};
    SKU sku{};
    for (const auto& [descriptorType, descriptorValue] :
         deviceIDDescriptors)                 // For each Descriptors
    {
        if (descriptorType == PLDM_FWUP_UUID) // Check UUID
        {
            std::ostringstream tempStream;
            for (int byte : std::get<0>(descriptorValue))
            {
                tempStream << std::setfill('0') << std::setw(2) << std::hex
                           << byte;
            }

            uuid = tempStream.str(); // Extract UUID
            std::transform(uuid.begin(), uuid.end(), uuid.begin(), ::toupper);
        }

        if (descriptorType == PLDM_FWUP_VENDOR_DEFINED) // Check SKU
        {
            const auto& [vendorDescTitle, vendorDescData] =
                std::get<VendorDefinedDescriptorInfo>(descriptorValue);
            if (vendorDescTitle == "APSKU")
            {
                if (vendorDescData.size() == 4)
                {
                    sku = std::format("0X{:02X}{:02X}{:02X}{:02X}",
                                      vendorDescData[0], vendorDescData[1],
                                      vendorDescData[2], vendorDescData[3]);
                }
                else
                {
                    std::string descBytes;
                    for (const auto& byte : vendorDescData)
                    {
                        descBytes += std::format("{:02x}", byte);
                    }
                    error(
                        "APSKU descriptor has invalid size {SIZE} bytes (must be 4 bytes), data: 0x{DATA}",
                        "SIZE", vendorDescData.size(), "DATA", descBytes);
                    return std::nullopt;
                }
            }
        }
    }

    return {{uuid, sku}};
}

exec::task<size_t> OtherDeviceUpdateManager::extractOtherDevicePkgs(
    const FirmwareDeviceIDRecords& fwDeviceIDRecords,
    const ComponentImageInfos& componentImageInfos)
{
    maxItemUpdaterTimeoutCacheSec = 0;
    co_await buildDeviceDescriptorMap();

    for (size_t index = 0; index < fwDeviceIDRecords.size(); ++index)
    {
        const auto& fwDeviceIDRecord = fwDeviceIDRecords[index];

        auto packageDescriptors = fetchDescriptorsFromPackage(fwDeviceIDRecord);
        if (!packageDescriptors)
        {
            continue;
        }

        const auto& [uuid, sku] = *packageDescriptors;
        if (uuid.empty())
        {
            continue;
        }

        auto it = otherDeviceDescriptorMap.find({uuid, sku});
        if (it == otherDeviceDescriptorMap.end())
        {
            continue;
        }
        auto& [service, objPath] = it->second;

        const auto& applicableCompVec =
            std::get<ApplicableComponents>(fwDeviceIDRecord);
        if (applicableCompVec.size() == 0)
        {
            error("Invalid applicable components");
            continue;
        }

        lg2::info("Found Component with UUID {UUID} and SKU {SKU}", "UUID",
                  uuid, "SKU", sku);

        // The debug token install record is handled by DebugToken
        if (std::get<1>(componentImageInfos[applicableCompVec[0]]) ==
            deadComponent)
        {
            continue;
        }
        uuidMappings[uuid] = it->second;
        auto timeout = co_await pldm::utils::coGetDbusProperty<uint64_t>(
            objPath, updateTimeoutProperty, updateTimeoutInterface, service);
        maxItemUpdaterTimeoutCacheSec =
            std::max(maxItemUpdaterTimeoutCacheSec, timeout);
    }
    co_return uuidMappings.size();
}

int OtherDeviceUpdateManager::getNumberOfProcessedImages()
{
    return uuidMappings.size();
}

exec::task<void> OtherDeviceUpdateManager::buildDeviceDescriptorMap()
{
    otherDeviceDescriptorMap.clear();
    recoveryUpdaterPaths.clear();

    const std::string uuidIface{
        sdbusplus::xyz::openbmc_project::Common::server::UUID::interface};
    const std::string skuIface{sdbusplus::xyz::openbmc_project::Inventory::
                                   Decorator::server::SKU::interface};
    const std::string searchRoot{"/xyz/openbmc_project/software/other"};
    const std::string uuidProp{"UUID"};
    const std::string skuProp{"SKU"};
    pldm::dbus::Interfaces updaters{Server::Update::interface};

    try
    {
        auto subtree =
            co_await pldm::utils::coGetSubTree(searchRoot, 0, updaters);

        for (const auto& [objPath, serviceMap] : subtree)
        {
            if (serviceMap.empty())
            {
                continue;
            }
            const std::string serviceName = serviceMap.begin()->first;
            const std::string objPathStr = objPath;

            std::string uuid;
            try
            {
                uuid = co_await pldm::utils::coGetDbusProperty<std::string>(
                    objPathStr, uuidProp, uuidIface, serviceName);
            }
            catch (const std::exception& e)
            {
                error("Failed to get UUID for {PATH} on {SERVICE}: {ERROR}",
                      "PATH", objPathStr, "SERVICE", serviceName, "ERROR", e);
                continue;
            }
            if (uuid.empty())
            {
                continue;
            }
            std::transform(uuid.begin(), uuid.end(), uuid.begin(), ::toupper);

            std::string sku;
            const auto& interfaces = serviceMap.begin()->second;
            if (std::find(interfaces.begin(), interfaces.end(), skuIface) !=
                interfaces.end())
            {
                sku = co_await pldm::utils::coGetDbusProperty<std::string>(
                    objPathStr, skuProp, skuIface, serviceName);
            }
            std::transform(sku.begin(), sku.end(), sku.begin(), ::toupper);

            otherDeviceDescriptorMap[{uuid, sku}] = {serviceName, objPathStr};
            otherDeviceDescriptorMap[{uuid, ""}] = {serviceName, objPathStr};

            if (std::find(interfaces.begin(), interfaces.end(),
                          UpdaterType::interface) != interfaces.end())
            {
                const auto type =
                    co_await pldm::utils::coGetDbusProperty<std::string>(
                        objPathStr, UpdaterType::property_names::type,
                        UpdaterType::interface, serviceName);
                if (type == sdbusplus::message::convert_to_string(
                                UpdaterType::Types::Recovery))
                {
                    recoveryUpdaterPaths.insert(objPathStr);
                }
            }
        }
    }
    catch (const std::exception& e)
    {
        error("buildDeviceDescriptorMap failed: {ERROR}", "ERROR", e);
    }
    co_return;
}

size_t OtherDeviceUpdateManager::getValidTargets(void)
{
    return validTargetCount;
}

bool OtherDeviceUpdateManager::noTargetedUpdateStarted() const
{
    if (targets.empty() || uuidMappings.empty())
    {
        return false;
    }
    return !updateStarted;
}

void OtherDeviceUpdateManager::updateValidTargets(void)
{
    // Called synchronously from the constructor — see header comment.
    // The remaining sync reads are bounded to this single call site at
    // startup of an update and intentionally use the sync dbusHandler so
    // the count is available when UpdateManager::processPackageDataDefer checks
    // getValidTargets() immediately after construction.
    std::vector<std::string> paths;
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
    validTargetCount = 0;
    for (auto& obj : paths)
    {
        try
        {
            auto uuid =
                std::get<std::string>(dbusHandler.getDbusPropertyVariant(
                    obj.c_str(), "UUID",
                    sdbusplus::xyz::openbmc_project::Common::server::UUID::
                        interface));
            if (uuid != "")
            {
                validTargetCount++;
            }
        }
        catch (const std::exception& e)
        {
            error(
                "Failed to read UUID property from software D-Bus objects, ERROR={ERROR}",
                "ERROR", e);
        }
    }
}

uint64_t OtherDeviceUpdateManager::getMaxItemUpdaterTimeoutSec() const
{
    return maxItemUpdaterTimeoutCacheSec;
}

} // namespace fw_update
} // namespace pldm
