/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION &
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
#include "em_config.hpp"

#include "libpldm/firmware_update.h"

#include "common/em_direct.hpp"
#include "common/utils.hpp"

#include <phosphor-logging/lg2.hpp>

#include <algorithm>
#include <exception>
#include <filesystem>
#include <format>
#include <limits>
#include <map>
#include <ranges>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#ifdef OEM_NVIDIA
#include "em_device_policy.hpp"
#include "oem/nvidia/common/em_device.hpp"
#endif

PHOSPHOR_LOG2_USING;

namespace pldm::fw_update::em_config
{

namespace
{

/** @brief Extract a uint16 ComponentIdentifier from a D-Bus variant that
 *         entity-manager may publish as several integral types.
 */
uint16_t extractUint16(const pldm::utils::PropertyValue& v)
{
    constexpr auto kMax = std::numeric_limits<uint16_t>::max();
    if (auto p = std::get_if<uint16_t>(&v))
    {
        return *p;
    }
    if (auto p = std::get_if<uint64_t>(&v))
    {
        if (*p > kMax)
        {
            throw std::out_of_range("uint64 value exceeds uint16 range");
        }
        return static_cast<uint16_t>(*p);
    }
    if (auto p = std::get_if<uint32_t>(&v))
    {
        if (*p > kMax)
        {
            throw std::out_of_range("uint32 value exceeds uint16 range");
        }
        return static_cast<uint16_t>(*p);
    }
    if (auto p = std::get_if<int64_t>(&v))
    {
        if (*p < 0 || *p > kMax)
        {
            throw std::out_of_range("int64 value out of uint16 range");
        }
        return static_cast<uint16_t>(*p);
    }
    if (auto p = std::get_if<double>(&v))
    {
        if (*p < 0 || *p > kMax)
        {
            throw std::out_of_range("double value out of uint16 range");
        }
        return static_cast<uint16_t>(*p);
    }
    throw std::bad_variant_access();
}

/** @brief Read the per-component definitions of a
 *         Configuration.PLDMFirmwareDevice entry.
 *
 *  entity-manager publishes each element of the nested Components array as
 *  a separate CHILD interface "<baseIntf>.Components<index>" on the same
 *  object path — NOT as flattened "Components<index><field>" properties on
 *  the parent interface. Each child interface carries Name,
 *  ComponentIdentifier and an optional Manufacturer. Per-component
 *  associations are published as three index-aligned string arrays
 *  (AssociationForward/Backward/Endpoint) on the same child interface —
 *  flat arrays survive PlatformExposes flattening where a nested object
 *  array would not — and are zipped here into each component's association
 *  list so firmware inventory can publish the inventory/activation
 *  associations the Redfish layer needs.
 *
 *                             (entity-manager)
 *  @param[in]  objPath      - PLDMFirmwareDevice object path
 *  @param[in]  baseIntf     - Configuration.PLDMFirmwareDevice interface
 *                             name
 *  @param[out] emComponents - id → {Name, Associations, Manufacturer}
 *  @param[out] idNameMap    - id → Name (for target filtering / fallback)
 *  @param[out] downstreamDevices - index → configuration, from the entries
 *                             whose ComponentIdentifier is
 *                             downstreamDeviceComponentId
 */
void unpackComponents(
    const std::string& objPath, const std::string& baseIntf,
    CreateComponentIdNameMap& emComponents, ComponentIdNameMap& idNameMap,
    std::map<DownstreamDeviceIndex, DownstreamDeviceConfig>& downstreamDevices)
{
    // Probe contiguous child interfaces Components0, Components1, ... until
    // one is absent (GetAll throws), mirroring how EM numbers them.
    for (size_t index = 0;; ++index)
    {
        const std::string compIntf =
            baseIntf + ".Components" + std::to_string(index);

        pldm::utils::PropertyMap cprops;
        try
        {
            cprops = pldm::utils::DBusHandler().getEmProperties(
                objPath.c_str(), compIntf.c_str());
        }
        catch (const std::exception&)
        {
            // No Components<index> child interface — end of the array.
            break;
        }
        if (cprops.empty())
        {
            break;
        }

        auto nameIt = cprops.find("Name");
        auto idIt = cprops.find("ComponentIdentifier");
        if (nameIt == cprops.end() || idIt == cprops.end())
        {
            continue;
        }

        std::string compName;
        try
        {
            compName = std::get<std::string>(nameIt->second);
        }
        catch (const std::exception&)
        {
            continue;
        }

        uint16_t compId = 0;
        try
        {
            compId = extractUint16(idIt->second);
        }
        catch (const std::exception&)
        {
            continue;
        }

        std::string manufacturer = "NVIDIA";
        if (auto it = cprops.find("Manufacturer"); it != cprops.end())
        {
            try
            {
                manufacturer = std::get<std::string>(it->second);
            }
            catch (const std::exception&)
            {}
        }

        // Per-component associations are published by entity-manager as
        // three index-aligned "as" arrays (AssociationForward/Backward/
        // Endpoint) — flat arrays survive PlatformExposes flattening onto
        // the Components<N> child interface, unlike a nested object array.
        // Zip them into the (forward, reverse, endpoint) tuples firmware
        // inventory copies onto the Software.Version
        // Association.Definitions.
        auto readStrList = [&cprops](const std::string& prop) {
            std::vector<std::string> v;
            if (auto it = cprops.find(prop); it != cprops.end())
            {
                try
                {
                    v = std::get<std::vector<std::string>>(it->second);
                }
                catch (const std::exception&)
                {}
            }
            return v;
        };
        const auto fwd = readStrList("AssociationForward");
        const auto bwd = readStrList("AssociationBackward");
        const auto endp = readStrList("AssociationEndpoint");
        Associations compAssocs;
        const size_t nAssoc = std::min({fwd.size(), bwd.size(), endp.size()});
        for (size_t i = 0; i < nAssoc; ++i)
        {
            compAssocs.emplace_back(fwd[i], bwd[i], endp[i]);
        }

        // A 0xFFFF entry describes a downstream device behind this FD, not a
        // component of the FD, so it never joins emComponents.
        if (compId == downstreamDeviceComponentId)
        {
            auto indexIt = cprops.find("DownstreamDeviceIndex");
            if (indexIt == cprops.end())
            {
                lg2::error(
                    "Downstream device entry has no DownstreamDeviceIndex: name={NAME}",
                    "NAME", compName);
                continue;
            }
            DownstreamDeviceIndex deviceIndex = 0;
            try
            {
                deviceIndex = extractUint16(indexIt->second);
            }
            catch (const std::exception&)
            {
                lg2::error(
                    "Downstream device entry has an invalid DownstreamDeviceIndex: name={NAME}",
                    "NAME", compName);
                continue;
            }
            DownstreamDeviceConfig config{
                deviceIndex, compName, std::move(compAssocs), {}};
            if (auto it = cprops.find("ManufacturerNameSource");
                it != cprops.end())
            {
                if (const auto* src = std::get_if<std::string>(&it->second))
                {
                    config.manufacturerNameSource = *src;
                }
            }
            else if (auto it = cprops.find("Manufacturer"); it != cprops.end())
            {
                if (const auto* name = std::get_if<std::string>(&it->second))
                {
                    config.manufacturer = *name;
                }
            }
            downstreamDevices[deviceIndex] = std::move(config);
            continue;
        }

        // UpdateOnly: the component's Software.Version object is owned by
        // another service (e.g. BMC firmware, component 16, owned by
        // BMC.Inventory). firmware inventory must only stamp SoftwareId on
        // it, never create a competing Purpose=Other object.
        bool updateOnly = false;
        if (auto it = cprops.find("UpdateOnly"); it != cprops.end())
        {
            try
            {
                updateOnly = std::get<bool>(it->second);
            }
            catch (const std::exception&)
            {}
        }

        emComponents[compId] = {compName, std::move(compAssocs), manufacturer,
                                updateOnly};
        idNameMap[compId] = compName;
    }
}

#ifdef OEM_NVIDIA
/** @brief Components of the PLDMDevice record of @p targetName (the
 *         NvDevice name), with associations and policy derived from the
 *         device kind. False when the device has no PLDMDevice record. */
bool unpackDeviceComponents(
    const std::string& targetName, CreateComponentIdNameMap& emComponents,
    ComponentIdNameMap& idNameMap,
    std::map<DownstreamDeviceIndex, DownstreamDeviceConfig>& downstreamDevices)
{
    auto record = pldm::em_device::pldmDevice(targetName);
    if (!record || record->components.empty())
    {
        return false;
    }
    auto dev = pldm::em_device::deviceByName(targetName);
    if (!dev)
    {
        warning("No NvDevice named {NAME} for its PLDMDevice record", "NAME",
                targetName);
        return false;
    }
    const auto prefix = pldm::em_device::platformPrefix();
    for (const auto& [compId, compName] : record->components)
    {
        auto rule =
            em_device_policy::componentRule(*dev, prefix, *record, compId);
        Associations compAssocs;
        if (!rule.updateOnly)
        {
            for (const auto& endpoint : rule.endpoints)
            {
                compAssocs.emplace_back(rule.forward, rule.backward, endpoint);
            }
            if (!rule.chassisEndpoint.empty())
            {
                compAssocs.emplace_back("inventory_chassis", rule.backward,
                                        rule.chassisEndpoint);
            }
        }
        emComponents[compId] = {compName, std::move(compAssocs),
                                rule.manufacturer, rule.updateOnly};
        idNameMap[compId] = compName;
    }
    for (const auto& [index, name] : record->downstreamDevices)
    {
        auto rule = em_device_policy::downstreamRule(*dev, *record);
        Associations assocs;
        for (const auto& endpoint : rule.endpoints)
        {
            assocs.emplace_back(rule.forward, rule.backward, endpoint);
        }
        downstreamDevices[index] = {index, name, std::move(assocs),
                                    rule.manufacturerNameSource};
    }
    return true;
}
#endif

} // namespace

std::string targetNameForEid(const Configurations& configurations,
                             pldm::eid mctpEid)
{
    // configured_by-resolved name (the only identity path).
    for (const auto& [emPath, mctpInfo] : configurations)
    {
        if (std::get<pldm::eid>(mctpInfo) != mctpEid)
        {
            continue;
        }
        const auto& nameOpt = std::get<std::optional<std::string>>(mctpInfo);
        if (nameOpt)
        {
            return *nameOpt;
        }
        break;
    }

    return {};
}

std::optional<DeviceComponentInfo> fetchComponentInfo(
    const Configurations& configurations, pldm::eid mctpEid)
{
    const std::string targetName = targetNameForEid(configurations, mctpEid);
    if (targetName.empty())
    {
        return std::nullopt;
    }

    constexpr auto pldmFwDeviceIntf =
        "xyz.openbmc_project.Configuration.PLDMFirmwareDevice";

    pldm::utils::GetSubTreeResponse subtree;
    try
    {
        subtree = pldm::utils::DBusHandler().getEmSubtree(
            "/xyz/openbmc_project/inventory", 0, {pldmFwDeviceIntf});
    }
    catch (const std::exception& e)
    {
        warning(
            "fetchComponentInfo: GetSubTree for PLDMFirmwareDevice failed for EID {EID}, error - {ERROR}",
            "EID", mctpEid, "ERROR", e);
        return std::nullopt;
    }

    for (const auto& [objPath, serviceMap] : subtree)
    {
        if (serviceMap.empty())
        {
            continue;
        }

        pldm::utils::PropertyMap props;
        try
        {
            props = pldm::utils::DBusHandler().getEmProperties(
                objPath.c_str(), pldmFwDeviceIntf);
        }
        catch (const std::exception& e)
        {
            warning(
                "fetchComponentInfo: reading props at {PATH} failed, error - {ERROR}",
                "PATH", objPath, "ERROR", e);
            continue;
        }

        auto nameIt = props.find("MCTPTargetName");
        if (nameIt == props.end())
        {
            continue;
        }
        const auto* namePtr = std::get_if<std::string>(&nameIt->second);
        if (namePtr == nullptr || *namePtr != targetName)
        {
            continue;
        }

        DeviceComponentInfo info;
        unpackComponents(objPath, pldmFwDeviceIntf, info.emComponents,
                         info.idNameMap, info.downstreamDevices);
        return info;
    }

#ifdef OEM_NVIDIA
    DeviceComponentInfo info;
    if (unpackDeviceComponents(targetName, info.emComponents, info.idNameMap,
                               info.downstreamDevices))
    {
        return info;
    }
#endif
    return std::nullopt;
}

bool isFirmwareInventoryOnlyComponent(const Associations& associations)
{
    // Updatable components carry the "activation" backward association to
    // their inventory item; inventory-only components (InfoROM, NVConfig)
    // carry only "active". A component with no associations declares
    // neither, so it is not classified inventory-only.
    if (associations.empty())
    {
        return false;
    }
    return std::ranges::none_of(associations, [](const auto& association) {
        return std::get<1>(association) == "activation";
    });
}

ExpectedComponentIdsByName expectedComponentIds(
    const CreateComponentIdNameMap& emComponents)
{
    ExpectedComponentIdsByName expected;
    for (const auto& [compId, component] : emComponents)
    {
        const auto& compName = std::get<0>(component);
        if (compName.empty() ||
            isFirmwareInventoryOnlyComponent(std::get<1>(component)))
        {
            continue;
        }
        expected[compName].insert(compId);
    }
    return expected;
}

std::set<std::string> fetchConfiguredFirmwareTargets()
{
    constexpr auto pldmFwDeviceIntf =
        "xyz.openbmc_project.Configuration.PLDMFirmwareDevice";

    std::set<std::string> targets;
    pldm::utils::GetSubTreeResponse subtree;
    try
    {
        subtree = pldm::utils::DBusHandler().getEmSubtree(
            "/xyz/openbmc_project/inventory", 0, {pldmFwDeviceIntf});
    }
    catch (const std::exception& e)
    {
        warning(
            "fetchConfiguredFirmwareTargets: GetSubTree for PLDMFirmwareDevice failed, error - {ERROR}",
            "ERROR", e);
        return targets;
    }

    for (const auto& [objPath, serviceMap] : subtree)
    {
        if (serviceMap.empty())
        {
            continue;
        }

        pldm::utils::PropertyMap props;
        try
        {
            props = pldm::utils::DBusHandler().getEmProperties(
                objPath.c_str(), pldmFwDeviceIntf);
        }
        catch (const std::exception& e)
        {
            warning(
                "fetchConfiguredFirmwareTargets: reading props at {PATH} failed, error - {ERROR}",
                "PATH", objPath, "ERROR", e);
            continue;
        }

        auto nameIt = props.find("MCTPTargetName");
        if (nameIt == props.end())
        {
            continue;
        }
        const auto* targetName = std::get_if<std::string>(&nameIt->second);
        if (targetName == nullptr || targetName->empty())
        {
            continue;
        }

        CreateComponentIdNameMap emComponents;
        ComponentIdNameMap idNameMap;
        std::map<DownstreamDeviceIndex, DownstreamDeviceConfig>
            downstreamDevices;
        unpackComponents(objPath, pldmFwDeviceIntf, emComponents, idNameMap,
                         downstreamDevices);
        if (!expectedComponentIds(emComponents).empty())
        {
            targets.insert(*targetName);
        }
    }

#ifdef OEM_NVIDIA
    const std::string suffix(pldm::em_device::pldmSuffix);
    for (const auto& objPath :
         pldm::em_device::objectsWith(pldm::em_device::pldmDeviceIntf))
    {
        auto props =
            pldm::em_device::getAll(objPath, pldm::em_device::pldmDeviceIntf);
        if (!props)
        {
            continue;
        }
        const auto recordName = pldm::em_device::stringProp(*props, "Name");
        if (!recordName.ends_with(suffix))
        {
            continue;
        }
        const auto targetName =
            recordName.substr(0, recordName.size() - suffix.size());
        CreateComponentIdNameMap emComponents;
        ComponentIdNameMap idNameMap;
        std::map<DownstreamDeviceIndex, DownstreamDeviceConfig>
            downstreamDevices;
        if (unpackDeviceComponents(targetName, emComponents, idNameMap,
                                   downstreamDevices) &&
            !expectedComponentIds(emComponents).empty())
        {
            targets.insert(targetName);
        }
    }
#endif
    return targets;
}

std::map<pldm::eid, std::set<std::string>> fetchStaticEidTargetNames()
{
    std::map<pldm::eid, std::set<std::string>> names;
    for (const char* intf :
         {"xyz.openbmc_project.Configuration.MCTPUSBDevice",
          "xyz.openbmc_project.Configuration.MCTPUSBTarget",
          "xyz.openbmc_project.Configuration.MCTPI2CTarget",
          "xyz.openbmc_project.Configuration.MCTPSPIDevice",
          "xyz.openbmc_project.Configuration.MCTPXROTTarget"})
    {
        pldm::utils::GetSubTreeResponse subtree;
        try
        {
            subtree = pldm::utils::DBusHandler().getEmSubtree(
                "/xyz/openbmc_project/inventory", 0, {intf});
        }
        catch (const std::exception& e)
        {
            warning(
                "fetchStaticEidTargetNames: GetSubTree for {INTF} failed, error - {ERROR}; skipping",
                "INTF", intf, "ERROR", e);
            continue;
        }

        for (const auto& [objPath, serviceMap] : subtree)
        {
            if (serviceMap.empty())
            {
                continue;
            }

            pldm::utils::PropertyMap props;
            try
            {
                props = pldm::utils::DBusHandler().getEmProperties(
                    objPath.c_str(), intf);
            }
            catch (const std::exception& e)
            {
                warning(
                    "fetchStaticEidTargetNames: reading props at {PATH} failed, error - {ERROR}; skipping",
                    "PATH", objPath, "ERROR", e);
                continue;
            }

            auto staticEid =
                pldm::utils::readOptionalEidProperty(props, "StaticEndpointID");
            auto nameIt = props.find("Name");
            if (!staticEid || nameIt == props.end())
            {
                continue;
            }
            const auto* name = std::get_if<std::string>(&nameIt->second);
            if (name != nullptr && !name->empty())
            {
                names[*staticEid].insert(*name);
            }
        }
    }

#ifdef OEM_NVIDIA
    for (const auto& dev : pldm::em_device::devices())
    {
        if (!dev.eid || dev.medium.empty() || dev.medium == "bridge")
        {
            continue;
        }
        names[static_cast<pldm::eid>(*dev.eid)].insert(dev.name);
    }
#endif
    return names;
}

namespace
{

/** @brief IEEE OUI (upper-case hex, in IEEE registry order) → registered
 *         organization name */
const std::map<std::string, std::string> ieeeOuiManufacturers{
    {"48B02D", "NVIDIA Corporation"},
    {"343607", "PINEWAVE PTE. LTD."},
    {"E8AC7E", "TERAHOP PTE.LTD."},
};

std::optional<std::string> manufacturerFromVendorDefined(
    const std::string& descriptorTitle, const Descriptors& descriptors)
{
    auto [first, last] = descriptors.equal_range(PLDM_FWUP_VENDOR_DEFINED);
    for (auto it = first; it != last; ++it)
    {
        const auto* info =
            std::get_if<VendorDefinedDescriptorInfo>(&it->second);
        if (info == nullptr ||
            std::get<VendorDefinedDescriptorTitle>(*info) != descriptorTitle)
        {
            continue;
        }
        const auto& data = std::get<VendorDefinedDescriptorData>(*info);
        auto value = utils::toString(variable_field{data.data(), data.size()});
        value.erase(value.find_last_not_of(' ') + 1);
        if (!value.empty())
        {
            return value;
        }
    }
    return std::nullopt;
}

std::optional<std::string> manufacturerFromIeeeOui(
    const Descriptors& descriptors)
{
    auto ouis = descriptors.equal_range(PLDM_FWUP_IEEE_ASSIGNED_COMPANY_ID);
    for (auto it = ouis.first; it != ouis.second; ++it)
    {
        const auto* data = std::get_if<DescriptorData>(&it->second);
        if (data == nullptr ||
            data->size() != PLDM_FWUP_IEEE_ASSIGNED_COMPANY_ID_LENGTH)
        {
            continue;
        }
        // The descriptor carries the OUI least significant byte first;
        // the IEEE registry lists it most significant byte first.
        std::string oui;
        for (auto byte : *data | std::views::reverse)
        {
            oui += std::format("{:02X}", byte);
        }
        if (auto name = ieeeOuiManufacturers.find(oui);
            name != ieeeOuiManufacturers.end())
        {
            return name->second;
        }
        // Unknown OUI: report it as is rather than guess a name.
        return oui;
    }
    return std::nullopt;
}

} // namespace

std::optional<std::string> downstreamManufacturer(
    const DownstreamDeviceConfig& config, const Descriptors& descriptors)
{
    if (config.manufacturerNameSource == "VendorPN")
    {
        return manufacturerFromVendorDefined(config.manufacturerNameSource,
                                             descriptors);
    }
    if (config.manufacturerNameSource == "IEEE_OUI")
    {
        return manufacturerFromIeeeOui(descriptors);
    }
    if (config.manufacturerNameSource.empty())
    {
        return config.manufacturer;
    }
    return std::nullopt;
}

std::optional<ExcludedInventoryPaths> fetchExcludedInventory()
{
    ExcludedInventoryPaths excluded;

    pldm::utils::DBusHandler bus;
    pldm::utils::GetSubTreeResponse subtree;
    try
    {
        subtree = bus.getEmSubtree("/xyz/openbmc_project/inventory", 0,
                                   {pldmExclusionIntf});
    }
    catch (const std::exception&)
    {
        // No PLDMExclusion config published; nothing excluded.
        return excluded;
    }
    if (subtree.empty() && !bus.emReachable())
    {
        return std::nullopt;
    }

    for (const auto& [objPath, serviceMap] : subtree)
    {
        if (serviceMap.empty())
        {
            continue;
        }

        pldm::utils::PropertyMap props;
        try
        {
            props = pldm::utils::DBusHandler().getEmProperties(
                objPath.c_str(), pldmExclusionIntf);
        }
        catch (const sdbusplus::exception_t& e)
        {
            warning(
                "fetchExcludedInventory: reading props at {PATH} failed, error - {ERROR}",
                "PATH", objPath, "ERROR", e);
            continue;
        }

        auto it = props.find(excludedInventoryProp);
        if (it == props.end())
        {
            continue;
        }
        const auto* paths = std::get_if<std::vector<std::string>>(&it->second);
        if (paths == nullptr)
        {
            warning(
                "fetchExcludedInventory: '{PROP}' at {PATH} is not an array of inventory paths",
                "PROP", excludedInventoryProp, "PATH", objPath);
            continue;
        }
        for (const auto& path : *paths)
        {
            if (path.empty())
            {
                warning(
                    "fetchExcludedInventory: ignoring empty '{PROP}' entry at {PATH}",
                    "PROP", excludedInventoryProp, "PATH", objPath);
                continue;
            }
            excluded.insert(path);
        }
    }

    return excluded;
}

namespace
{
/** @brief The forward association name naming the entity-manager inventory
 *         object that configures an MCTP endpoint. */
constexpr auto configuredByAssociationName = "configured_by";

/** @brief Property carrying the (forward, reverse, endpoint) triples on
 *         @ref associationDefinitionsIntf. */
constexpr auto associationsProp = "Associations";

/** @brief mctpreactor's MCTP control service path for an endpoint object. */
constexpr auto mctpNetworksPath = "/au/com/codeconstruct/mctp1/networks/";

} // namespace

std::optional<dbus::ObjectPath> fetchConfiguredByPath(pldm::eid mctpEid,
                                                      NetworkId networkId)
{
    const std::string endpointPath =
        std::string(mctpNetworksPath) + std::to_string(networkId) +
        "/endpoints/" + std::to_string(mctpEid);

    pldm::utils::PropertyValue value;
    try
    {
        // mctpreactor publishes it: no ObjectMapper lookup of the owner
        value = pldm::utils::DBusHandler().getDbusPropertyVariant(
            pldm::utils::em_direct::mctpReactorService, endpointPath.c_str(),
            associationsProp, associationDefinitionsIntf);
    }
    catch (const std::exception&)
    {
        // No Association.Definitions published for this endpoint.
        return std::nullopt;
    }

    const auto* assocs = std::get_if<Associations>(&value);
    if (assocs == nullptr)
    {
        return std::nullopt;
    }
    for (const auto& [forward, _, path] : *assocs)
    {
        if (forward == configuredByAssociationName)
        {
            return path;
        }
    }
    return std::nullopt;
}

bool isExcludedPath(const ExcludedInventoryPaths& excludedPaths,
                    const dbus::ObjectPath& path)
{
    if (excludedPaths.contains(path))
    {
        return true;
    }
    // entity-manager policy lists devices by name; match the last segment.
    const auto name = std::filesystem::path(path).filename().string();
    return !name.empty() && excludedPaths.contains(dbus::ObjectPath(name));
}

bool isExcludedInventory(const ExcludedInventoryPaths& excludedPaths,
                         pldm::eid mctpEid, NetworkId networkId)
{
    // nothing is excluded: no need to ask who configures the endpoint
    if (excludedPaths.empty())
    {
        return false;
    }
    auto path = fetchConfiguredByPath(mctpEid, networkId);
    return path.has_value() && isExcludedPath(excludedPaths, *path);
}

} // namespace pldm::fw_update::em_config
