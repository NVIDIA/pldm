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

#include "activation.hpp"
#include "aggregate_update_manager.hpp"
#include "common/instance_id.hpp"
#include "common/types.hpp"
#include "common/utils.hpp"
#include "config.hpp"
#include "device_updater.hpp"
#include "em_config.hpp"
#include "firmware_inventory.hpp"
#include "inventory_manager.hpp"
#include "requester/handler.hpp"
#include "requester/mctp_endpoint_discovery.hpp"
#include "update_manager.hpp"

#include <libpldm/pldm.h>

#include <exec/start_detached.hpp>
#include <phosphor-logging/lg2.hpp>

#include <algorithm>
#include <format>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef OEM_NVIDIA
#include "em_device_policy.hpp"
#include "oem/nvidia/common/em_device.hpp"
#endif

namespace pldm
{

class MctpDiscoveryHandlerIntf;

namespace fw_update
{

/** @class Manager
 *
 * This class handles all the aspects of the PLDM FW update specification for
 * the MCTP devices
 */
class Manager : public pldm::MctpDiscoveryHandlerIntf
{
  public:
    Manager() = delete;
    Manager(const Manager&) = delete;
    Manager(Manager&&) = delete;
    Manager& operator=(const Manager&) = delete;
    Manager& operator=(Manager&&) = delete;
    ~Manager() override = default;

    /**
     * @brief Constructor for the PLDM Firmware Update Manager
     *
     *  @param[in] event - reference to PLDM daemon's main event loop
     *  @param[in] handler - PLDM request handler
     *  @param[in] requester - Managing instance ID for PLDM requests
     *  @param[in] fwUpdateConfigFile - Config file for firmware update
     *  @param[in] fwDebug - Verbosity flag to enable debug traces for fw update
     */
    explicit Manager(const pldm::utils::DBusHandler* dbusHandler, Event& event,
                     requester::Handler<requester::Request>& handler,
                     InstanceIdDb& instanceIdDb,
                     const std::filesystem::path& fwUpdateConfigFile,
                     bool fwDebug) :
        inventoryMgr(dbusHandler, handler, instanceIdDb,
                     std::bind_front(&Manager::createInventory, this),
                     std::bind_front(&Manager::updateInventory, this),
                     std::bind_front(&Manager::createDownstreamInventory, this),
                     descriptorMap, downstreamDescriptorMap, componentInfoMap,
                     downstreamComponentInfoMap),
        updateManager(
            event, handler, instanceIdDb, descriptorMap, componentInfoMap,
            componentNameMap, fwDebug,
            // manager_internal_test.cpp triggers false-positive
            // clang-analyzer-unix.Malloc and
            // clang-analyzer-cplusplus.NewDeleteLeaks diagnostics.
            // NOLINTNEXTLINE
            [this](mctp_eid_t eid, bool isTarget,
                   bool preUpdateValidation) -> exec::task<int> {
                // The update-time refresh set can include an EID already
                // excluded from firmware update; re-check here too.
                if (isEidExcludedFromFwUpdate(eid))
                {
                    info(
                        "EID {EID} excluded from PLDM firmware update by configuration; not refreshing",
                        "EID", eid);
                    co_return PLDM_SUCCESS;
                }
                dbus::MctpInterfaces mctpInterfaces;
                getMctpInterfaces(mctpInterfaces);

                co_return co_await inventoryMgr.refreshSingleEndpoint(
                    eid, mctpInterfaces, isTarget, preUpdateValidation);
            },
            expectedComponentIdsByEid,
            [this](mctp_eid_t eid) { return isEidExcludedFromFwUpdate(eid); },
            [this](mctp_eid_t eid) {
                return em_config::targetNameForEid(configurations, eid);
            },
            [this]() { return configuredFirmwareTargets(); },
            []() { return em_config::fetchStaticEidTargetNames(); },
            downstreamDescriptorMap, downstreamComponentInfoMap,
            downstreamDeviceNameMap),
        fwInventoryManager(pldm::utils::DBusHandler::getBus(), fwInventoryInfo,
                           componentInfoMap, componentNameMap,
                           downstreamComponentInfoMap, downstreamDeviceNameMap)
    {
        inventoryMgr.setDeviceNameCallback([this](mctp_eid_t eid) {
            return updateManager.getDeviceName(eid);
        });
        try
        {
            parseConfig(fwUpdateConfigFile, fwInventoryInfo,
                        componentNameMapInfo);
        }
        catch (const std::exception& e)
        {
            error("Error while parsing json.", "ERROR", e);
        }
    }

    /** @brief Discover MCTP endpoints that support the PLDM firmware update
     *         specification and create component name information for creating
     *         message registry entries.
     *
     *  An endpoint entity-manager has excluded from firmware update (see
     *  em_config::fetchExcludedInventory()) is filtered out before any of
     *  that: it is never discovered, never named, never given firmware
     *  inventory.
     *
     *  @param[in] mctpInfos - <EID, UUID> for every MCTP endpoint
     *  @param[in] signalMctpIfMap - UUID→InterfaceMap cache built from the
     *             InterfacesAdded signal payload; empty on the startup path
     */
    void handleMctpEndpoints(
        const MctpInfos& mctpInfos,
        const dbus::MctpInterfaces& signalMctpIfMap) override
    {
        // Use the signal payload cache to avoid ObjectMapper calls during boot.
        // Fall back to a full D-Bus scan only for UUIDs not covered by the
        // cache (startup path: cache is empty, ObjectMapper is ready).
        dbus::MctpInterfaces mctpInterfaces = signalMctpIfMap;

        bool needFallback = std::any_of(
            mctpInfos.begin(), mctpInfos.end(), [&](const auto& info) {
                return !mctpInterfaces.contains(std::get<1>(info));
            });
        if (needFallback)
        {
            warning(
                "handleMctpEndpoints: signal cache missing UUIDs, falling back to D-Bus scan");
            getMctpInterfaces(mctpInterfaces);
        }

        // Filter out anything entity-manager has opted out of firmware
        // update before any handling proceeds for it: no PLDM command, no
        // component naming, no firmware inventory. The exclusion set is
        // fetched once and cached for the life of this Manager.
        MctpInfos allowedMctpInfos;
        allowedMctpInfos.reserve(mctpInfos.size());
        for (const auto& mctpInfo : mctpInfos)
        {
            const auto mctpEid = std::get<eid>(mctpInfo);
            // Recorded for every EID seen here, excluded or not, so a later
            // call from an independent refresh path can re-check it - see
            // isEidExcludedFromFwUpdate().
            eidNetworkIdCache[mctpEid] = std::get<NetworkId>(mctpInfo);
            if (isEidExcludedFromFwUpdate(mctpEid))
            {
                info(
                    "EID {EID} excluded from PLDM firmware update by configuration; not handling",
                    "EID", mctpEid);
                continue;
            }
            allowedMctpInfos.push_back(mctpInfo);
        }

        inventoryMgr.discoverFDs(allowedMctpInfos, mctpInterfaces);
        for (const auto& [eid, uuid, mediumType, networkId, _, bindingType,
                          localEid] : allowedMctpInfos)
        {
            // Source per-component naming/Associations/Manufacturer from the
            // entity-manager Configuration.PLDMFirmwareDevice.Components array
            // (joined by MCTPTargetName). Falls back to the legacy JSON-parsed
            // componentNameMapInfo only if no EM entry is present.
            if (!populateComponentInfoFromEM(eid))
            {
                ComponentIdNameMap componentIdNameMap;
                if (componentNameMapInfo.matchInventoryEntry(
                        mctpInterfaces[uuid], componentIdNameMap))
                {
                    componentNameMap[eid] = componentIdNameMap;
                }
            }
        }

        // Endpoint delivery grows the discovered device scope; republish the
        // AllowedPreUpdateValidation capability.
        updateManager.refreshAllowedPreUpdateValidation();
    }

    /** @brief Whether an EID is currently excluded from PLDM firmware
     *         update (see em_config::fetchExcludedInventory()).
     *
     *  Shared by handleMctpEndpoints() and the update-time descriptor
     *  refresh path (UpdateManager's refreshSingleEndpointCallback), which
     *  can reach an EID handleMctpEndpoints() has already excluded. The
     *  exclusion set is fetched once and reused here. An EID with no
     *  cached network ID (never seen by handleMctpEndpoints()) is treated
     *  as not excluded, and does not trigger that fetch, so a check ahead
     *  of the first handleMctpEndpoints() cannot cache the set early.
     *
     *  @param[in] mctpEid - MCTP endpoint
     *  @return true if the endpoint is excluded from firmware update
     */
    /** @brief The configured PLDM firmware devices the pre-update
     *         validation gate requires to be reachable.
     *
     *  Every entity-manager PLDMFirmwareDevice with an updatable component,
     *  minus devices excluded from firmware update. Exclusion is matched
     *  through the endpoints currently known in configurations; a device
     *  excluded by configuration but never discovered stays in scope.
     *
     *  @return the configured, non-excluded device names
     */
    std::set<std::string> configuredFirmwareTargets()
    {
        auto targets = em_config::fetchConfiguredFirmwareTargets();
        for (const auto& [emPath, mctpInfo] : configurations)
        {
            const auto& name = std::get<std::optional<std::string>>(mctpInfo);
            if (name && isEidExcludedFromFwUpdate(std::get<eid>(mctpInfo)))
            {
                targets.erase(*name);
            }
        }
        return targets;
    }

    bool isEidExcludedFromFwUpdate(eid mctpEid)
    {
        auto it = eidNetworkIdCache.find(mctpEid);
        if (it == eidNetworkIdCache.end())
        {
            return false;
        }
        if (!excludedInventoryCache)
        {
            excludedInventoryCache = em_config::fetchExcludedInventory();
            if (!excludedInventoryCache)
            {
                // entity-manager is not readable: decide nothing yet
                return false;
            }
        }
        if (excludedInventoryCache->empty())
        {
            return false;
        }
        // The configured_by path is the key of the endpoint's entry in
        // configurations: no read of it unless the endpoint is not there.
        for (const auto& [emPath, mctpInfo] : configurations)
        {
            if (std::get<eid>(mctpInfo) == mctpEid &&
                std::get<NetworkId>(mctpInfo) == it->second)
            {
                return em_config::isExcludedPath(*excludedInventoryCache,
                                                 emPath);
            }
        }
        return em_config::isExcludedInventory(*excludedInventoryCache, mctpEid,
                                              it->second);
    }

    /** @brief Create firmware inventory and write the device UUID +
     *         EC-SKU/AP-SKU to the entity-manager-owned RoT chassis.
     *
     *  RoT chassis objects are not created by pldmd; entity-manager owns
     *  them via Configuration.PLDMDeviceInventory.CreateInventoryPath. pldmd
     *  writes the dynamic Common.UUID + SKU decorator to that EM-created object
     *  (and the AP-SKU to the optional UpdateInventoryPath if declared). This
     * is the inventory-creation path, so the UUID is written here;
     * updateInventory (the refresh path) deliberately does not re-write it —
     * see writeDeviceInventoryIdentity().
     *
     *  @param[in] eid - MCTP endpoint
     *  @param[in] uuid - MCTP UUID
     */
    void createInventory(eid eid, UUID uuid,
                         dbus::MctpInterfaces& mctpInterfaces)
    {
        writeDeviceInventoryIdentity(eid, uuid, /*writeUuid=*/true);
        if (componentInfoMap.contains(eid))
        {
            // Ensure EVERY component the device reports has a name, even those
            // absent from the EM Components array. EM-declared names (from
            // populateComponentInfoFromEM) are kept; any device-reported
            // component without one gets the fallback
            // "<targetName>_C<ComponentIdentifier>" (or a generated name when
            // no configured_by target name is available).
            std::string targetName =
                em_config::targetNameForEid(configurations, eid);
#ifdef OEM_NVIDIA
            if (auto record = pldm::em_device::pldmDevice(targetName);
                record && !record->firmwareName.empty())
            {
                targetName = record->firmwareName;
            }
#endif
            auto& componentIdNameMap = componentNameMap[eid];
            for (const auto& [compKey, compInfo] : componentInfoMap[eid])
            {
                if (componentIdNameMap.contains(compKey.second))
                {
                    continue;
                }
                if (!targetName.empty())
                {
                    componentIdNameMap[compKey.second] =
                        std::format("{}_C{}", targetName, compKey.second);
                }
                else
                {
                    componentIdNameMap[compKey.second] = std::format(
                        "PLDM_Device_Firmware_Device_{}_Component_{}_{}",
                        static_cast<int>(eid), compKey.second,
                        pldm::utils::generateSwId());
                }
            }
            fwInventoryManager.createEntry(eid, uuid, mctpInterfaces);
        }
    }

    /** @brief Create the firmware inventory of the downstream devices behind
     *         a Firmware Device Proxy
     *
     *  Runs once GetDownstreamFirmwareParameters has delivered the whole
     *  parameter table. When the FDP's entity-manager entry has a Components
     *  element with ComponentIdentifier 0xFFFF whose DownstreamDeviceIndex
     *  matches the device's index, the device is named after that element's
     *  Name and takes its Associations and ManufacturerNameSource. Any other
     *  device is named after the FDP that proxies it:
     *  "<targetName>_DownstreamDevice_<index>", falling back to a name
     *  generated from the endpoint when the FDP has no configured_by target
     *  name. This mirrors the component naming in createInventory().
     *
     *  @param[in] eid - MCTP endpoint of the FDP
     */
    void createDownstreamInventory(eid eid)
    {
        if (!downstreamComponentInfoMap.contains(eid))
        {
            return;
        }

        const auto targetName =
            em_config::targetNameForEid(configurations, eid);
        auto& deviceIndexNameMap = downstreamDeviceNameMap[eid];
        // Rebuilt from scratch on every call: a reused EID can be a
        // different physical device or a different EM target name, so a
        // cached name from an earlier discovery must not be allowed to
        // stick around and be reused for the new device at the same index.
        deviceIndexNameMap.clear();
        fw_inventory::Manager::DownstreamDeviceMetaMap deviceMeta;
        for (const auto& [deviceIndex, compInfo] :
             downstreamComponentInfoMap.at(eid))
        {
            const DownstreamDeviceConfig* config = nullptr;
            if (auto eidIt = downstreamDeviceConfigMap.find(eid);
                eidIt != downstreamDeviceConfigMap.end())
            {
                if (auto it = eidIt->second.find(deviceIndex);
                    it != eidIt->second.end())
                {
                    config = &it->second;
                }
            }

            if (config != nullptr)
            {
                deviceIndexNameMap[deviceIndex] = config->name;

                Manufacturer manufacturer = "NVIDIA";
                if (auto descs = downstreamDescriptorMap.find(eid);
                    descs != downstreamDescriptorMap.end())
                {
                    if (auto dev = descs->second.find(deviceIndex);
                        dev != descs->second.end())
                    {
                        manufacturer = em_config::downstreamManufacturer(
                                           *config, dev->second)
                                           .value_or(manufacturer);
                    }
                }
                deviceMeta[deviceIndex] = {config->associations, manufacturer};
            }
            else if (!targetName.empty())
            {
                deviceIndexNameMap[deviceIndex] = std::format(
                    "{}_DownstreamDevice_{}", targetName, deviceIndex);
            }
            else
            {
                deviceIndexNameMap[deviceIndex] = std::format(
                    "PLDM_Device_Firmware_Device_{}_DownstreamDevice_{}",
                    static_cast<int>(eid), deviceIndex);
            }
        }
        fwInventoryManager.setDownstreamDeviceMeta(eid, std::move(deviceMeta));
        fwInventoryManager.createDownstreamEntries(eid);
    }

    /** @brief Update firmware inventory based on refreshed descriptor and
     *         firmware parameter information, and re-write the device
     *         EC-SKU/AP-SKU to the entity-manager-owned RoT chassis.
     *
     *  @param[in] eid - MCTP endpoint
     *  @param[in] uuid - MCTP UUID (used for the firmware inventory entry)
     *  @param[in] mctpInterfaces - MCTP interface information
     */
    void updateInventory(eid eid, UUID uuid,
                         dbus::MctpInterfaces& mctpInterfaces)
    {
        writeDeviceInventoryIdentity(eid, uuid, /*writeUuid=*/false);
        if (componentInfoMap.contains(eid))
        {
            fwInventoryManager.updateEntry(eid, uuid, mctpInterfaces);
        }
    }

    /** @brief Update Active Firmware Version for the given eid
     * This method is called whenever platform event is received for firmware
     * version change.
     *  Data Structure containing active firmware version is updated for all the
     * components associated with the input eid in the
     * initiateGetActiveFirmwareVersion method, and then in updateFWVersion
     * method, for each component, dbus is updated only if there's a change in
     * firmware version
     *
     *  @param[in] eid - MCTP endpoint
     */
    void updateFWInventory(eid eid)
    {
        try
        {
            UpdateFWVersionCallBack updateFWVersionCallback =
                [this](uint8_t eid) {
                    this->fwInventoryManager.updateFWVersion(eid);
                };
            exec::start_detached(stdexec::on(
                stdexec::inline_scheduler{},
                inventoryMgr.initiateGetActiveFirmwareVersion(
                    eid, updateFWVersionCallback) |
                    stdexec::then([eid](int rc) {
                        if (rc)
                        {
                            error(
                                "Failed to refresh firmware version for EID={EID}, RC={RC}",
                                "EID", eid, "RC", rc);
                        }
                    })));
        }
        catch (const std::exception& e)
        {
            error("Error while updating Firmware version.", "ERROR", e);
        }
    }

    /** @brief Refresh downstream device inventory for the given eid
     *
     *  Called when an already-discovered endpoint comes back Available.
     *  updateFWInventory() only refreshes the endpoint's own firmware
     *  version and does not rediscover the devices it proxies, so a
     *  downstream population change while the endpoint was offline would
     *  otherwise leave stale or missing downstream Software.Version objects
     *  until the next full discovery.
     *
     *  @param[in] eid - MCTP endpoint
     */
    void refreshDownstreamInventory(eid eid)
    {
        try
        {
            exec::start_detached(stdexec::on(
                stdexec::inline_scheduler{},
                inventoryMgr.refreshDownstreamInventory(eid) |
                    stdexec::then([eid](int rc) {
                        if (rc)
                        {
                            info(
                                "Downstream inventory refresh skipped for endpoint ID {EID}, RC={RC}",
                                "EID", eid, "RC", rc);
                        }
                    })));
        }
        catch (const std::exception& e)
        {
            error("Error while refreshing downstream inventory.", "ERROR", e);
        }
    }

    void handleConfigurations(const Configurations& configurations) override
    {
        this->configurations = configurations;
        inventoryMgr.setConfigurations(configurations);

        // EM configuration delivery is when the updatable device scope
        // becomes (or stops being) known, so republish the
        // AllowedPreUpdateValidation capability here.
        updateManager.refreshAllowedPreUpdateValidation();
    }

    /** @brief Helper function to invoke registered handlers for
     *         the removed MCTP endpoints
     *
     *  Clears cached data associated with the removed endpoints:
     *  - descriptorMap
     *  - mctpEidMap
     *
     *  D-Bus objects (device/firmware inventory) are intentionally
     *  preserved as they were created during initial discovery.
     *
     *  @param[in] mctpInfos - information of removed MCTP endpoints
     */
    void handleRemovedMctpEndpoints(const MctpInfos& mctpInfos) override
    {
        inventoryMgr.removeFDs(mctpInfos);
        // Drop the cached network ID too, so a reused EID isn't checked
        // against the old endpoint's network.
        for (const auto& mctpInfo : mctpInfos)
        {
            eidNetworkIdCache.erase(std::get<eid>(mctpInfo));
        }
    }

    /** @brief Helper function to invoke registered handlers for
     *  updating the availability status of the MCTP endpoint
     *
     *  @param[in] mctpInfo - information of the target endpoint
     *  @param[in] availability - new availability status
     */
    void updateMctpEndpointAvailability(const MctpInfo&, Availability) override
    {
        return;
    }

    /** @brief Handle PLDM request for the commands in the FW update
     *         specification
     *
     *  @param[in] eid - Remote MCTP Endpoint ID
     *  @param[in] command - PLDM command code
     *  @param[in] request - PLDM request message
     *  @param[in] requestLen - PLDM request message length
     *
     *  @return PLDM response message
     */
    Response handleRequest(mctp_eid_t eid, Command command,
                           const pldm_msg* request, size_t reqMsgLen)
    {
        return updateManager.handleRequest(eid, command, request, reqMsgLen);
    }

    /** @brief Notify that a PLDM FW update response has been sent
     *
     *  @param[in] eid - Remote MCTP Endpoint ID
     *  @param[in] success - true if sendMsg succeeded
     */
    void onResponseSendComplete(mctp_eid_t eid, bool success)
    {
        updateManager.onResponseSendComplete(eid, success);
    }

    void onlineMctpEndpoint([[maybe_unused]] const UUID& uuid,
                            [[maybe_unused]] const eid& eid) override
    {
        this->updateFWInventory(eid);
        this->refreshDownstreamInventory(eid);
    }

    void offlineMctpEndpoint([[maybe_unused]] const UUID& uuid,
                             [[maybe_unused]] const eid& eid) override
    {
        // placeholder
    }

    /** @brief Get Active EIDs.
     *
     *  @param[in] addr - MCTP address of terminus
     *  @param[in] terminiNames - MCTP terminus name
     */
    std::optional<mctp_eid_t> getActiveEidByName(const std::string&) override
    {
        return std::nullopt;
    }

  private:
    /** @brief Get MCTP interfaces from D-Bus
     *
     *  Queries D-Bus for MCTP endpoint information and builds the
     *  mctpInterfaces map used for inventory operations.
     *
     *  @param[out] mctpInterfaces - Map of UUID to interface properties
     */
    void getMctpInterfaces(dbus::MctpInterfaces& mctpInterfaces)
    {
        dbus::ObjectValueTree objects;
        std::set<dbus::Service> mctpCtrlServices;
        auto& bus = pldm::utils::DBusHandler::getBus();
        const dbus::Interfaces ifaceList{"xyz.openbmc_project.MCTP.Endpoint"};
        pldm::utils::GetSubTreeResponse getSubTreeResponse;

        try
        {
            getSubTreeResponse = utils::DBusHandler().getSubtree(
                "/au/com/codeconstruct/mctp1/networks", 0, ifaceList);
        }
        catch (const sdbusplus::exception_t& e)
        {
            error(
                "Failed to getSubtree call at path '{PATH}' and interface '{INTERFACE}', error - {ERROR} ",
                "ERROR", e, "PATH", MCTPPath, "INTERFACE", MCTPInterface);
            return;
        }

        for (const auto& [objPath, mapperServiceMap] : getSubTreeResponse)
        {
            for (const auto& [serviceName, interfaces] : mapperServiceMap)
            {
                mctpCtrlServices.emplace(serviceName);
            }
        }

        for (const auto& service : mctpCtrlServices)
        {
            try
            {
                auto method = bus.new_method_call(
                    service.c_str(), "/au/com/codeconstruct/mctp1",
                    "org.freedesktop.DBus.ObjectManager", "GetManagedObjects");
                auto reply = bus.call(method);
                reply.read(objects);
            }
            catch (const sdbusplus::exception_t& e)
            {
                error(
                    "Failed to GetManagedObjects call at path '{PATH}' and service '{SERVICE}', error - {ERROR} ",
                    "ERROR", e, "PATH", MCTPPath, "SERVICE", service);
                continue;
            }

            for (const auto& [objectPath, interfaces] : objects)
            {
                for (const auto& [intfName, properties] : interfaces)
                {
                    if (intfName == EndpointUUID)
                    {
                        auto uuidIt = properties.find("UUID");
                        if (uuidIt == properties.end())
                        {
                            continue;
                        }
                        const auto* uuidPtr =
                            std::get_if<std::string>(&uuidIt->second);
                        if (uuidPtr == nullptr)
                        {
                            continue;
                        }
                        mctpInterfaces[*uuidPtr] = interfaces;
                    }
                }
            }
        }
    }

    /** @brief Descriptor information of all the discovered MCTP endpoints */
    DescriptorMap descriptorMap;

    /** Downstream descriptor information of all the discovered MCTP endpoints
     */
    DownstreamDescriptorMap downstreamDescriptorMap;

    /** Component information of all the discovered MCTP endpoints */
    ComponentInfoMap componentInfoMap;

    /** Configuration bindings from the Entity Manager */
    Configurations configurations;

    /** @brief Expected (updatable) component identifiers per endpoint,
     *         derived from the entity-manager
     *         Configuration.PLDMFirmwareDevice.Components metadata
     *         (populated alongside componentNameMap in
     *         populateComponentInfoFromEM); consumed by the pre-update
     *         validation gate */
    ExpectedComponentIdsByEid expectedComponentIdsByEid;

    /** @brief Cached result of em_config::fetchExcludedInventory(). */
    std::optional<ExcludedInventoryPaths> excludedInventoryCache;

    /** @brief MCTP network ID last seen for each EID handleMctpEndpoints()
     *         has processed, excluded or not. Lets
     *         isEidExcludedFromFwUpdate() re-check an EID by EID alone. */
    std::unordered_map<eid, NetworkId> eidNetworkIdCache;

    /** @brief Config info to create D-Bus firmware inventory */
    FirmwareInventoryInfo fwInventoryInfo;

    /** @brief Config info to create message registry entries for fw update */
    ComponentNameMapInfo componentNameMapInfo;

    /** @brief Component information to create message registries */
    ComponentNameMap componentNameMap;

    /** @brief Component information of the downstream devices of the managed
     *         FDPs */
    DownstreamComponentInfoMap downstreamComponentInfoMap;

    /** @brief D-Bus object names of the downstream devices, derived from the
     *         name of the FDP that proxies them */
    DownstreamDeviceFwInvNameMap downstreamDeviceNameMap;

    /** @brief Entity-manager downstream device configuration of each FDP, by
     *         downstream device index */
    std::unordered_map<eid,
                       std::map<DownstreamDeviceIndex, DownstreamDeviceConfig>>
        downstreamDeviceConfigMap;

    /** @brief PLDM firmware inventory/discovery manager */
    InventoryManager inventoryMgr;

    /** @brief PLDM firmware update manager */
    UpdateManager updateManager;

    /** @brief Firmware inventory D-Bus object manager */
    fw_inventory::Manager fwInventoryManager;

    /** @brief Populate per-component naming/Associations/Manufacturer from the
     *         entity-manager Configuration.PLDMFirmwareDevice.Components array.
     *
     *  The EM-config D-Bus reads live in em_config; this hands the fetched
     *  metadata to the firmware inventory manager (drives one Software.Version
     *  per component with RelatedItem and per-component update Task name) and
     *  seeds componentNameMap[eid] (id → Name) for target filtering and the
     *  name fallback.
     *
     *  @param[in] eid - MCTP endpoint
     *  @return true if a matching PLDMFirmwareDevice entry was found and
     * applied
     */
    bool populateComponentInfoFromEM(eid eid)
    {
        // Drop any previous expectation first, so a reused EID or changed EM
        // Components metadata cannot leave stale component IDs behind.
        expectedComponentIdsByEid.erase(eid);
        // A reused EID must not inherit the previous device's downstream
        // naming when the new one has no entity-manager entry.
        downstreamDeviceConfigMap.erase(eid);
        auto info = em_config::fetchComponentInfo(configurations, eid);
        if (!info)
        {
            return false;
        }
        fwInventoryManager.setEmComponentObjects(eid, info->emComponents);
        if (!info->downstreamDevices.empty())
        {
            downstreamDeviceConfigMap[eid] = std::move(info->downstreamDevices);
        }
        if (!info->idNameMap.empty())
        {
            // Record the expected (updatable) component identifiers for the
            // pre-update validation gate from the same EM Components
            // metadata. Inventory-only components (only an "active"
            // association, e.g. InfoROM) are not expected: no package
            // carries an image for them. Excluded EIDs never reach this
            // point (handleMctpEndpoints skips them), so the map stays
            // exclusion-clean.
            auto expected = em_config::expectedComponentIds(info->emComponents);
            if (!expected.empty())
            {
                expectedComponentIdsByEid[eid] = std::move(expected);
            }
            componentNameMap[eid] = std::move(info->idNameMap);
        }
        return true;
    }

    /** @brief Write the device identity (UUID + EC-SKU/AP-SKU) to the
     *         entity-manager-owned RoT chassis.
     *
     *  pldmd creates no inventory objects: the RoT chassis is created
     *  by entity-manager from Configuration.PLDMDeviceInventory. This helper
     *  resolves the device's PLDMDeviceInventory config entry by string-match
     *  on MCTPTargetName, then writes the device identity onto the EM-owned
     *  objects: Common.UUID (only when @p writeUuid) + EC-SKU to
     *  CreateInventoryPath (the RoT chassis) and AP-SKU to the optional
     *  UpdateInventoryPath. Writes are applied when-ready (immediate Set plus
     * an InterfacesAdded retry).
     *
     *  @p writeUuid is true only on inventory creation (createInventory). On a
     *  refresh (updateInventory) it is false: the UUID is static, and the
     *  blocking per-write ObjectMapper lookup it incurred during the periodic
     *  firmware refresh serialised ~1s per object, stalling the event loop long
     *  enough to drop in-flight PLDM responses.
     *
     *  @param[in] eid - MCTP endpoint
     *  @param[in] uuid - device UUID obtained over MCTP/PLDM
     *  @param[in] writeUuid - write Common.UUID (creation path only)
     */
    void writeDeviceInventoryIdentity(eid eid, const UUID& uuid, bool writeUuid)
    {
        const std::string targetName =
            em_config::targetNameForEid(configurations, eid);
        if (targetName.empty())
        {
            // No configured_by-resolved name: cannot match a
            // PLDMDeviceInventory entry. Nothing to write (device may simply
            // have no RoT chassis).
            return;
        }

        constexpr auto pldmDeviceInventoryIntf =
            "xyz.openbmc_project.Configuration.PLDMDeviceInventory";

        pldm::utils::GetSubTreeResponse subtree;
        try
        {
            subtree = pldm::utils::DBusHandler().getEmSubtree(
                "/xyz/openbmc_project/inventory", 0, {pldmDeviceInventoryIntf});
        }
        catch (const std::exception& e)
        {
            error(
                "writeDeviceInventoryIdentity: GetSubTree for PLDMDeviceInventory failed for EID {EID}, error - {ERROR}",
                "EID", eid, "ERROR", e);
            return;
        }

        for (const auto& [objPath, serviceMap] : subtree)
        {
            if (serviceMap.empty())
            {
                continue;
            }

            std::string entryTargetName;
            std::string createPath;
            std::string updatePath;
            try
            {
                auto props = pldm::utils::DBusHandler().getEmProperties(
                    objPath.c_str(), pldmDeviceInventoryIntf);
                if (auto it = props.find("MCTPTargetName"); it != props.end())
                {
                    if (auto* p = std::get_if<std::string>(&it->second))
                    {
                        entryTargetName = *p;
                    }
                }
                if (auto it = props.find("CreateInventoryPath");
                    it != props.end())
                {
                    if (auto* p = std::get_if<std::string>(&it->second))
                    {
                        createPath = *p;
                    }
                }
                if (auto it = props.find("UpdateInventoryPath");
                    it != props.end())
                {
                    if (auto* p = std::get_if<std::string>(&it->second))
                    {
                        updatePath = *p;
                    }
                }
            }
            catch (const std::exception& e)
            {
                error(
                    "writeDeviceInventoryIdentity: failed reading PLDMDeviceInventory props at {PATH}, error - {ERROR}",
                    "PATH", objPath, "ERROR", e);
                continue;
            }

            if (entryTargetName != targetName)
            {
                continue;
            }
            writeIdentityTo(eid, uuid, writeUuid, createPath, updatePath);
            return;
        }

#ifdef OEM_NVIDIA
        // Topology-described device: paths follow from the device kind.
        auto dev = pldm::em_device::deviceByName(targetName);
        if (!dev)
        {
            return;
        }
        auto paths = em_device_policy::inventoryPaths(
            *dev, pldm::em_device::platformPrefix());
        if (paths)
        {
            writeIdentityTo(eid, uuid, writeUuid, paths->create, paths->update);
        }
#endif
    }

    /** @brief Write UUID / EC-SKU onto the RoT chassis (@p createPath) and
     *         AP-SKU onto the update target (@p updatePath). */
    void writeIdentityTo(eid eid, const UUID& uuid, bool writeUuid,
                         const std::string& createPath,
                         const std::string& updatePath)
    {
        constexpr auto uuidIntf = "xyz.openbmc_project.Common.UUID";
        constexpr auto skuIntf = "xyz.openbmc_project.Inventory.Decorator.SKU";

        // Extract EC-SKU / AP-SKU from the device's vendor-defined PLDM
        // descriptors (origin/develop parity).
        std::string ecsku;
        std::string apsku;
        if (auto descIt = descriptorMap.find(eid);
            descIt != descriptorMap.end())
        {
            std::tie(ecsku, apsku) = extractSkus(descIt->second);
        }

        // Write the device identity onto the EM-owned objects, retrying
        // when each object/interface appears (never depending on NSM):
        //   - RoT chassis (CreateInventoryPath): Common.UUID (on inventory
        //     creation only) + EC-SKU
        //   - update target (UpdateInventoryPath): AP-SKU
        // The UUID is written once, when the inventory is created
        // (writeUuid), never on a refresh. The SKUs are written only when
        // they differ from the last value written for this EID: pldmd is
        // the sole authority for them, so an unchanged refresh would
        // otherwise re-issue an identical blocking D-Bus Set (with its
        // synchronous ObjectMapper lookup) per object every cycle and stall
        // the event loop long enough to drop in-flight PLDM responses. A
        // real SKU change (post-update) differs and still writes;
        // onInventoryObjectAdded repopulates a re-created object
        // regardless.
        auto& lastSku = lastWrittenSkus[eid];
        if (!createPath.empty())
        {
            if (writeUuid)
            {
                writeInventoryPropWhenReady(createPath, uuidIntf, "UUID", uuid);
            }
            if (ecsku != lastSku.ecsku)
            {
                writeInventoryPropWhenReady(createPath, skuIntf, "SKU", ecsku);
                lastSku.ecsku = ecsku;
            }
        }
        if (!updatePath.empty() && apsku != lastSku.apsku)
        {
            writeInventoryPropWhenReady(updatePath, skuIntf, "SKU", apsku);
            lastSku.apsku = apsku;
        }
    }

    /** @brief A deferred identity write onto an inventory object. */
    struct PendingInventoryWrite
    {
        std::string interface;
        std::string property;
        std::string value;
    };

    /** @brief Parse EC-SKU and AP-SKU from a device's PLDM descriptors
     *         (vendor-defined "ECSKU"/"APSKU", 4 bytes each, formatted
     *         0xAABBCCDD). Ported from origin/develop device_inventory.
     *
     *  @param[in] descriptors - the device's PLDM descriptors
     *  @return {ecsku, apsku}; either may be empty if absent
     */
    static std::pair<std::string, std::string> extractSkus(
        const Descriptors& descriptors)
    {
        std::string ecsku;
        std::string apsku;
        for (const auto& [descType, descValue] : descriptors)
        {
            if (descType != PLDM_FWUP_VENDOR_DEFINED)
            {
                continue;
            }
            const VendorDefinedDescriptorInfo* vddi =
                std::get_if<VendorDefinedDescriptorInfo>(&descValue);
            if (vddi == nullptr)
            {
                continue;
            }
            const auto& [title, data] = *vddi;
            if (data.size() != 4)
            {
                continue;
            }
            if (title == "ECSKU")
            {
                ecsku = std::format("0x{:02X}{:02X}{:02X}{:02X}", data[0],
                                    data[1], data[2], data[3]);
            }
            else if (title == "APSKU")
            {
                apsku = std::format("0x{:02X}{:02X}{:02X}{:02X}", data[0],
                                    data[1], data[2], data[3]);
            }
        }
        return {ecsku, apsku};
    }

    /** @brief Write a string property onto an entity-manager-owned inventory
     *         object, retrying when the object/interface appears.
     *
     *  pldmd no longer owns these objects (EM creates the RoT chassis), so a
     *  one-shot Set races EM/NSM object creation. Mirroring origin/develop's
     *  updateSKUOnMatch, this tries the Set immediately (covers the already-
     *  present case) and arms an InterfacesAdded watch on the path so the write
     *  lands when the object appears with the interface — making pldmd the sole
     *  authority for the value and never depending on NSM to populate it.
     *
     *  @param[in] objPath   - target inventory object path
     *  @param[in] interface - interface hosting the property
     *  @param[in] property  - property name
     *  @param[in] value     - value to write (no-op if empty)
     */
    void writeInventoryPropWhenReady(
        const std::string& objPath, const std::string& interface,
        const std::string& property, const std::string& value)
    {
        if (objPath.empty() || value.empty())
        {
            return;
        }
        // Record (or refresh) the pending write so onInventoryObjectAdded can
        // (re)apply it; dedupe so repeated create/update calls don't
        // accumulate.
        auto& writes = pendingInventoryWrites[objPath];
        bool updated = false;
        for (auto& pending : writes)
        {
            if (pending.interface == interface && pending.property == property)
            {
                pending.value = value;
                updated = true;
                break;
            }
        }
        if (!updated)
        {
            writes.push_back({interface, property, value});
        }
        trySetInventoryProp(objPath, interface, property, value);
        if (!inventoryAddedMatches.contains(objPath))
        {
            inventoryAddedMatches.try_emplace(
                objPath, pldm::utils::DBusHandler::getBus(),
                sdbusplus::bus::match::rules::interfacesAdded() +
                    sdbusplus::bus::match::rules::argNpath(0, objPath),
                std::bind_front(&Manager::onInventoryObjectAdded, this));
        }
    }

    /** @brief Best-effort synchronous Set; failure before the object exists is
     *         expected and retried by onInventoryObjectAdded. */
    void trySetInventoryProp(const std::string& objPath,
                             const std::string& interface,
                             const std::string& property,
                             const std::string& value)
    {
        try
        {
            pldm::utils::DBusMapping dbusMapping{objPath, interface, property,
                                                 "string"};
            pldm::utils::DBusHandler().setDbusProperty(
                dbusMapping, pldm::utils::PropertyValue{value});
            info("Wrote {PROP} onto inventory object {PATH}", "PROP", property,
                 "PATH", objPath);
        }
        catch (const std::exception& e)
        {
            debug("Deferring {PROP} on {PATH} until ready: {ERROR}", "PROP",
                  property, "PATH", objPath, "ERROR", e);
        }
    }

    /** @brief InterfacesAdded handler: (re)apply pending writes for the path
     *         whose interface is now present. Ported from updateSKUOnMatch. */
    void onInventoryObjectAdded(sdbusplus::message_t& msg)
    {
        sdbusplus::object_path objPath;
        dbus::InterfaceMap interfaces;
        try
        {
            msg.read(objPath, interfaces);
        }
        catch (const std::exception&)
        {
            return;
        }
        auto it = pendingInventoryWrites.find(objPath.str);
        if (it == pendingInventoryWrites.end())
        {
            return;
        }
        for (const auto& write : it->second)
        {
            if (interfaces.contains(write.interface))
            {
                trySetInventoryProp(objPath.str, write.interface,
                                    write.property, write.value);
            }
        }
    }

    /** @brief Pending identity writes per inventory object path, applied when
     *         the object appears. */
    std::unordered_map<std::string, std::vector<PendingInventoryWrite>>
        pendingInventoryWrites;

    /** @brief InterfacesAdded watches per inventory object path. */
    std::unordered_map<std::string, sdbusplus::bus::match_t>
        inventoryAddedMatches;

    /** @brief Last EC-SKU/AP-SKU written per EID. writeDeviceInventoryIdentity
     *         skips an unchanged SKU on refresh so it doesn't re-issue an
     *         identical blocking D-Bus Set every cycle. pldmd is the sole
     *         authority for these values, so the in-memory record is
     *         authoritative (no D-Bus read-back needed). */
    struct WrittenSkus
    {
        std::string ecsku;
        std::string apsku;
    };
    std::unordered_map<eid, WrittenSkus> lastWrittenSkus;
};

} // namespace fw_update

} // namespace pldm
