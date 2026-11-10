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

#include <libpldm/firmware_update.h>

#include <com/nvidia/Software/ISSU/server.hpp>
#include <sdbusplus/server.hpp>
#include <sdbusplus/server/object.hpp>
#include <xyz/openbmc_project/Association/Definitions/server.hpp>
#include <xyz/openbmc_project/Inventory/Decorator/Asset/server.hpp>
#include <xyz/openbmc_project/Software/Activation/server.hpp>
#include <xyz/openbmc_project/Software/Version/server.hpp>

class FirmwareInventoryTest;
class FirmwareInventoryTestInstance;

namespace pldm::fw_update::fw_inventory
{

using VersionIntf = sdbusplus::xyz::openbmc_project::Software::server::Version;
using AssociationIntf =
    sdbusplus::xyz::openbmc_project::Association::server::Definitions;
using DecoratorAssetIntf =
    sdbusplus::xyz::openbmc_project::Inventory::Decorator::server::Asset;
using IssuIntf = sdbusplus::server::com::nvidia::software::ISSU;

using Ifaces = sdbusplus::server::object::object<VersionIntf, AssociationIntf,
                                                 DecoratorAssetIntf, IssuIntf>;

/** @class Entry
 *
 *  Implementation of firmware inventory D-Bus object implementing the D-Bus
 *  interfaces.
 *
 *  a) xyz.openbmc_project.Software.Version
 *  b) xyz.openbmc_project.Association.Definitions
 *  c) xyz.openbmc_project.Inventory.Decorator.Asset
 *  d) com.nvidia.Software.ISSU (Supported: bit 1, self-contained,
 *     of the component's ComponentActivationMethods from the last
 *     GetFirmwareParameters)
 */
class Entry : public Ifaces
{
  public:
    Entry() = delete;
    ~Entry() = default;
    Entry(const Entry&) = delete;
    Entry& operator=(const Entry&) = delete;
    Entry(Entry&&) = delete;
    Entry& operator=(Entry&&) = delete;

    const std::string upFwdAssociation = "software_version";
    const std::string upRevAssociation = "updateable";

    /** @brief Constructor
     *
     *  @param[in] bus  - Bus to attach to
     *  @param[in] objPath - D-Bus object path
     *  @param[in] version - Version string
     *  @param[in] swId - Software ID. Pass an empty string to leave the
     *                     property unset; bmcweb only surfaces SoftwareId on
     *                     Redfish when it is non-empty.
     *  @param[in] manufacturer - Manufacturer string
     *  @param[in] issuSupported - Initial value of the
     *             ISSU.Supported property
     */
    explicit Entry(sdbusplus::bus_t& bus, const std::string& objPath,
                   const std::string& versionStr, const std::string& swId,
                   const std::string& manufacturer, bool issuSupported);

    /** @brief Create association {"software_version", "updateable"} between
     * software version object and "/xyz/openbmc_project/software"
     *
     *  @param[in] swObjPath - "/xyz/openbmc_project/software"
     */
    void createUpdateableAssociation(const std::string& swObjPath);

    /** @brief Create association defined in parameters
     *
     *  @param[in] fwdAssociation - Association forward
     *  @param[in] revAssociation - Association reverse
     *  @param[in] objPath - D-Bus object path
     */
    void createAssociation(const std::string fwdAssociation,
                           const std::string revAssociation,
                           const std::string& objPath);

    /** @brief Update Active Firmware version
     *
     *  @param[in] version - Version string
     */
    void setVersion(const std::string& versionStr);

    /** @brief Update the entry from a re-read of GetFirmwareParameters;
     *         emits PropertiesChanged for what changed
     *
     *  @param[in] versionStr - Version string
     *  @param[in] issuSupported - true when ComponentActivationMethods
     *                             carries the self-contained bit
     */
    void refresh(const std::string& versionStr, bool issuSupported);
};

/** @brief Whether a component's ComponentActivationMethods carries the
 *         self-contained activation method (bit 1)
 *
 *  @param[in] activationMethods - ComponentActivationMethods of the component
 *                                 from GetFirmwareParameters
 */
constexpr bool isIssuSupported(CompActivationMethods activationMethods)
{
    return activationMethods & (1 << PLDM_ACTIVATION_SELF_CONTAINED);
}

/** @brief Whether a component record from GetFirmwareParameters or
 *         GetDownstreamFirmwareParameters carries the self-contained
 *         activation method
 *
 *  @param[in] compInfo - component record of a firmware device or of a
 *                        downstream device
 */
template <typename Info>
constexpr bool isIssuSupported(const Info& compInfo)
    requires requires { std::get<CompActivationMethods>(compInfo); }
{
    return isIssuSupported(std::get<CompActivationMethods>(compInfo));
}

/** @class Manager
 *
 *  Object manager for firmware inventory objects
 */
class Manager
{
  public:
    Manager() = delete;
    ~Manager() = default;
    Manager(const Manager&) = delete;
    Manager& operator=(const Manager&) = delete;
    Manager(Manager&&) = delete;
    Manager& operator=(Manager&&) = delete;

    /** @brief Constructor
     *
     *  @param[in] bus  - Bus to attach to
     *  @param[in] firmwareInventoryInfo - Config info for firmware inventory
     *  @param[in] componentInfoMap - Component information of managed FDs
     *  @param[in] componentNameMap - Component name map for D-Bus paths
     *  @param[in] downstreamComponentInfoMap - Component information of the
     *                                          downstream devices of managed
     *                                          FDPs
     *  @param[in] downstreamDeviceNameMap - Downstream device name map for
     *                                       D-Bus paths
     */
    explicit Manager(
        sdbusplus::bus_t& bus,
        const FirmwareInventoryInfo& firmwareInventoryInfo,
        const ComponentInfoMap& componentInfoMap,
        const ComponentNameMap& componentNameMap,
        const DownstreamComponentInfoMap& downstreamComponentInfoMap,
        const DownstreamDeviceFwInvNameMap& downstreamDeviceNameMap);

    /** @brief Create firmware inventory object
     *
     *  @param[in] eid - MCTP endpointID
     *  @param[in] uuid - MCTP UUID
     *  @param[in] deviceObjPath - Object path of the device inventory object
     */
    void createEntry(pldm::eid eid, const pldm::UUID& uuid,
                     dbus::MctpInterfaces& mctpInterfaces);

    /** @brief Update existing firmware inventory objects
     *
     *  @param[in] eid - MCTP endpointID
     *  @param[in] uuid - MCTP UUID
     *  @param[in] mctpInterfaces - MCTP interface information
     */
    void updateEntry(pldm::eid eid, const pldm::UUID& uuid,
                     dbus::MctpInterfaces& mctpInterfaces);

    /** @brief Create the firmware inventory objects of the downstream devices
     *         behind a Firmware Device Proxy
     *
     *  One Software.Version object per downstream device, named after the FDP
     *  so the objects read as belonging to it. Each carries the updateable
     *  association, since pldmd updates a downstream device through
     *  RequestDownstreamDeviceUpdate.
     *
     *  @param[in] eid - MCTP endpointID of the FDP
     */
    void createDownstreamEntries(pldm::eid eid);

    /** @brief Update firmware version
     *
     *  @param[in] eid - MCTP endpointID
     */
    void updateFWVersion(pldm::eid eid);

    /** @brief Provide per-component metadata sourced from the entity-manager
     *         Configuration.PLDMFirmwareDevice.Components array for an
     * endpoint.
     *
     *  When present for an EID, createEntry() prefers this EM-sourced
     * map (component Name, Associations → RelatedItem, optional Manufacturer)
     * over the legacy JSON-parsed firmwareInventoryInfo. Match is by
     *  ComponentIdentifier against the PLDM GetFirmwareParameters response.
     *
     *  @param[in] eid - MCTP endpointID
     *  @param[in] components - ComponentIdentifier → {Name, Associations,
     *                          Manufacturer}
     */
    void setEmComponentObjects(pldm::eid eid,
                               const CreateComponentIdNameMap& components)
    {
        emComponentObjectMap[eid] = components;
    }

    /** @brief Per-downstream-device metadata sourced from entity-manager and
     *         the device's descriptors */
    struct DownstreamDeviceMeta
    {
        Associations associations;
        Manufacturer manufacturer;
    };
    using DownstreamDeviceMetaMap =
        std::map<DownstreamDeviceIndex, DownstreamDeviceMeta>;

    /** @brief Provide the Associations and Manufacturer of the downstream
     *         devices behind an FDP; createDownstreamEntries() applies them.
     *         Devices without an entry get no associations and the default
     *         Manufacturer.
     *
     *  @param[in] eid - MCTP endpoint of the FDP
     *  @param[in] meta - downstream device index → metadata
     */
    void setDownstreamDeviceMeta(pldm::eid eid, DownstreamDeviceMetaMap meta)
    {
        downstreamDeviceMetaMap[eid] = std::move(meta);
    }

    const std::string swBasePath = "/xyz/openbmc_project/software";

  private:
    sdbusplus::bus_t& bus;

    /** @brief Config info for firmware inventory */
    const FirmwareInventoryInfo& firmwareInventoryInfo;

    /** @brief Component information needed for the update of the managed FDs */
    const ComponentInfoMap& componentInfoMap;

    /** @brief Component name map for D-Bus object paths */
    const ComponentNameMap& componentNameMap;

    /** @brief Component information of the downstream devices of managed FDPs
     */
    const DownstreamComponentInfoMap& downstreamComponentInfoMap;

    /** @brief Downstream device name map for D-Bus object paths */
    const DownstreamDeviceFwInvNameMap& downstreamDeviceNameMap;

    /** @brief Per-endpoint component metadata sourced from entity-manager
     *         Configuration.PLDMFirmwareDevice.Components.
     */
    std::unordered_map<eid, CreateComponentIdNameMap> emComponentObjectMap;

    /** @brief Metadata of the downstream devices behind each FDP */
    std::unordered_map<eid, DownstreamDeviceMetaMap> downstreamDeviceMetaMap;

    /** @brief Map to store firmware inventory objects */
    std::map<std::pair<eid, CompIdentifier>, std::unique_ptr<Entry>>
        firmwareInventoryMap;

    /** @brief Map to store the firmware inventory objects of the downstream
     *         devices, keyed by the FDP endpoint and the device index */
    std::map<std::pair<eid, DownstreamDeviceIndex>, std::unique_ptr<Entry>>
        downstreamInventoryMap;

    /** @brief D-Bus signal match for objects to be updated with SoftwareID*/
    std::vector<sdbusplus::bus::match_t> updateFwMatch;

    /** @brief Lookup table to find the SoftwareID for the input D-Bus object
     */
    std::unordered_map<dbus::ObjectPath, std::string> compIdentifierLookup;

    /** @brief Update SoftwareID on the D-Bus object and register for
     *         InterfaceAdded signal to update if the D-Bus object is created
     *         again.
     *
     *  @param[in] objPath - D-Bus object path
     *  @param[in] compId - Component Identifier
     */
    void updateSwId(const dbus::ObjectPath& objPath, const std::string& compId);

    /** @brief Update SoftwareID on the D-Bus object
     *
     *  @param[in] msg - D-Bus message
     */
    void updateSwIdOnSignal(sdbusplus::message::message& msg);
};

} // namespace pldm::fw_update::fw_inventory

namespace pldm::fw_update
{

class FirmwareInventory;
using SoftwareActivation = sdbusplus::server::object_t<
    sdbusplus::xyz::openbmc_project::Software::server::Activation>;
using SoftwareVersion = sdbusplus::server::object_t<
    sdbusplus::xyz::openbmc_project::Software::server::Version>;
using SoftwareAssociationDefinitions = sdbusplus::server::object_t<
    sdbusplus::xyz::openbmc_project::Association::server::Definitions>;
using SoftwareVersionPurpose = SoftwareVersion::VersionPurpose;

class FirmwareInventory
{
  public:
    friend class ::FirmwareInventoryTest;
    friend class ::FirmwareInventoryTestInstance;
    FirmwareInventory() = delete;
    FirmwareInventory(const FirmwareInventory&) = delete;
    FirmwareInventory(FirmwareInventory&&) = delete;
    FirmwareInventory& operator=(const FirmwareInventory&) = delete;
    FirmwareInventory& operator=(FirmwareInventory&&) = delete;

    /**
     * @brief Constructor
     * @param[in] softwareIdentifier - Software identifier containing EID and
     *                                 component identifier
     * @param[in] softwarePath - D-Bus object path for the firmware inventory
     * entry
     * @param[in] generatedId - Software hash identifier
     * @param[in] softwareVersion - Active version of the firmware
     * @param[in] associatedEndpoint - D-Bus object path of the endpoint
     * associated with the firmware
     * @param[in] descriptors - Descriptors associated with the firmware
     * @param[in] componentInfo - Component information associated with the
     * firmware
     * @param[in] purpose - Purpose of the software version, default is Other
     * @note The descriptors and componentInfo parameters are reserved for
     * future use and currently not used in the implementation.
     */
    explicit FirmwareInventory(
        SoftwareIdentifier softwareIdentifier, const std::string& softwarePath,
        const std::string& generatedId, const std::string& softwareVersion,
        const std::string& associatedEndpoint,
        SoftwareVersionPurpose purpose = SoftwareVersionPurpose::Other);

  private:
    sdbusplus::bus_t& bus = utils::DBusHandler::getBus();

    /**
     * @brief Software identifier containing EID and component identifier
     */
    SoftwareIdentifier softwareIdentifier;

    /**
     * @brief The D-Bus object path for the firmware inventory entry, obtained
     * by
     */
    std::string softwarePath;
    SoftwareAssociationDefinitions association;
    SoftwareVersion version;

    /**
     * @brief Software activation object that represents the activation state
     *        of the firmware
     */
    SoftwareActivation activation;
};

} // namespace pldm::fw_update
