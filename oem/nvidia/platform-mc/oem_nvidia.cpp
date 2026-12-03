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
#include "oem_nvidia.hpp"

#include "common/dBusAsyncUtils.hpp"
#include "common/utils.hpp"
#include "mirrorEffecter.hpp"
#include "oem/nvidia/common/em_device.hpp"
#include "oem/nvidia/platform-mc/remoteDebug.hpp"
#include "pcoreDump.hpp"
#include "platform-mc/state_sensor.hpp"
#include "platform-mc/state_set/ethIBPortLinkState.hpp"
#include "platform-mc/state_set/presenceState.hpp"
#include "platform-mc/terminus.hpp"
#include "staticPowerHint.hpp"

#include <phosphor-logging/lg2.hpp>

#include <algorithm>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace pldm::pdr;

namespace pldm
{
namespace platform_mc
{

namespace nvidia
{

static void processEffecterPowerCapPdr(Terminus& terminus,
                                       nvidia_oem_effecter_powercap_pdr* pdr,
                                       uint16_t oemRecordId)
{
    auto& effecters = terminus.numericEffecters;

    for (auto it = effecters.begin(); it != effecters.end();)
    {
        auto& effecter = *it;

        // Use the PLDM OEM PDR header's oemRecordId for the match: the firmware
        // stores the real effecter ID there (including any per-CPU prefix),
        // while the vendor-specific associated_effecterid always uses
        // CPU_0-namespace IDs and mismatches for CPU_1.
        if (effecter->effecterId != oemRecordId)
        {
            it++;
            continue;
        }

#ifdef NVIDIA_DISABLE_EDPP_EFFECTERS
        // filter out CPU's EDPp Volatile and EDPp Non-Volatile effecters
        if (pdr->oem_effecter_powercap ==
                static_cast<uint8_t>(
                    OemPowerCapPersistence::OEM_POWERCAP_EDPP_VOLATILE) ||
            pdr->oem_effecter_powercap ==
                static_cast<uint8_t>(
                    OemPowerCapPersistence::OEM_POWERCAP_EDPP_NONVOLATILE))
        {
            it = effecters.erase(it);
            continue;
        }
#endif

        auto persistenceIntf = std::make_unique<OemPersistenceIntf>(
            utils::DBusHandler().getBus(), effecter->path.c_str());
        bool persistence =
            ((pdr->oem_effecter_powercap ==
              static_cast<uint8_t>(
                  OemPowerCapPersistence::OEM_POWERCAP_TDP_NONVOLATILE)) ||
             (pdr->oem_effecter_powercap ==
              static_cast<uint8_t>(
                  OemPowerCapPersistence::OEM_POWERCAP_EDPP_NONVOLATILE)))
                ? true
                : false;
        persistenceIntf->persistent(persistence);
        effecter->oemIntfs.push_back(std::move(persistenceIntf));

        ++it;
    }
}

static void processEffecterStoragePdr(Terminus& terminus,
                                      nvidia_oem_effecter_storage_pdr* pdr,
                                      uint16_t oemRecordId)
{
    for (auto& effecter : terminus.stateEffecters)
    {
        // Same oemRecordId-based match as processEffecterPowerCapPdr.
        if (effecter->effecterId != oemRecordId)
        {
            continue;
        }

        auto secureStateIntf = std::make_unique<OemStorageIntf>(
            utils::DBusHandler().getBus(), effecter->path.c_str());
        bool secureState =
            (pdr->oem_effecter_storage ==
             static_cast<uint8_t>(
                 OemStorageSecureState::OEM_STORAGE_SECURE_VARIABLE))
                ? true
                : false;
        secureStateIntf->secure(secureState);
        effecter->oemIntfs.push_back(std::move(secureStateIntf));
    }
}

void nvidiaInitTerminus(Terminus& terminus)
{
    for (const auto& pdr : terminus.oemPdrs)
    {
        const auto& [iana, recordId, data] = pdr;

        if (iana != NvidiaIana)
        {
            continue;
        }

        if (data.size() < sizeof(nvidia_oem_pdr))
        {
            continue;
        }

        nvidia_oem_pdr* commonPdr = (nvidia_oem_pdr*)data.data();
        NvidiaOemPdrType type =
            static_cast<NvidiaOemPdrType>(commonPdr->oem_pdr_type);

        switch (type)
        {
            case NvidiaOemPdrType::NVIDIA_OEM_PDR_TYPE_EFFECTER_POWERCAP:
                if (data.size() < sizeof(nvidia_oem_effecter_powercap_pdr))
                {
                    continue;
                }
                processEffecterPowerCapPdr(
                    terminus, (nvidia_oem_effecter_powercap_pdr*)commonPdr,
                    recordId);
                break;
            case NvidiaOemPdrType::NVIDIA_OEM_PDR_TYPE_EFFECTER_STORAGE:
                if (data.size() < sizeof(nvidia_oem_effecter_storage_pdr))
                {
                    continue;
                }
                processEffecterStoragePdr(
                    terminus, (nvidia_oem_effecter_storage_pdr*)commonPdr,
                    recordId);
                break;
            default:
                continue;
        }
    }

    // remote debug
    std::shared_ptr<StateEffecter> remoteDebugStateEffecter = nullptr;
    std::shared_ptr<NumericEffecter> remoteDebugNumericEffecter = nullptr;
    std::shared_ptr<StateSensor> remoteDebugStateSensor = nullptr;

    // static power hint
    std::shared_ptr<NumericEffecter> staticPowerHintTemperatureEffecter =
        nullptr;
    std::shared_ptr<NumericEffecter> staticPowerHintWorkloadFactorEffecter =
        nullptr;
    std::shared_ptr<NumericEffecter> staticPowerHintCpuClockFrequencyEffecter =
        nullptr;
    std::shared_ptr<NumericEffecter> staticPowerHintNumberOfCoresEffecter =
        nullptr;
    std::shared_ptr<NumericEffecter> staticPowerHintPowerEstimationEffecter =
        nullptr;

    std::shared_ptr<NumericEffecter> pcoreDumpEffecter = nullptr;

    for (auto effecter : terminus.stateEffecters)
    {
        const std::vector<StateSetData>& declaredStateSets =
            std::get<std::vector<StateSetData>>(effecter->effecterInfo);
        if (oem_nvidia::OemRemoteDebugIntf::hasDebugStateSets(
                declaredStateSets, effecter->stateSets))
        {
            remoteDebugStateEffecter = effecter;
            break;
        }
    }

    for (auto effecter : terminus.numericEffecters)
    {
        auto& [containerId, entityType, entityInstance] = effecter->entityInfo;
        if (entityType == PLDM_OEM_ENTITY_TYPE_MIRROR)
        {
            NumericEffecterValueInft::createMirrorValueIntf(*effecter);
        }
        else if (effecter->getBaseUnit() == PLDM_SENSOR_UNIT_MINUTES &&
                 entityType == PLDM_ENTITY_SYS_BOARD)
        {
            remoteDebugNumericEffecter = effecter;
        }
        else if (effecter->getBaseUnit() == PLDM_SENSOR_UNIT_WATTS &&
                 entityType == PLDM_ENTITY_SYS_BOARD)
        {
            staticPowerHintPowerEstimationEffecter = effecter;
        }
        else if (effecter->getBaseUnit() == PLDM_SENSOR_UNIT_NONE &&
                 entityType == PLDM_ENTITY_SYS_BOARD)
        {
            staticPowerHintWorkloadFactorEffecter = effecter;
        }
        else if (effecter->getBaseUnit() == PLDM_SENSOR_UNIT_DEGRESS_C &&
                 entityType == PLDM_ENTITY_SYS_BOARD)
        {
            staticPowerHintTemperatureEffecter = effecter;
        }
        else if (effecter->getBaseUnit() == PLDM_SENSOR_UNIT_HERTZ &&
                 entityType == PLDM_ENTITY_SYS_BOARD)
        {
            staticPowerHintCpuClockFrequencyEffecter = effecter;
        }
        else if (effecter->getBaseUnit() == PLDM_SENSOR_UNIT_COUNTS &&
                 entityType == PLDM_ENTITY_SYS_BOARD &&
                 effecter->path.find("PowerHint") != std::string::npos)
        {
            staticPowerHintNumberOfCoresEffecter = effecter;
        }
        else if (effecter->getBaseUnit() == PLDM_SENSOR_UNIT_COUNTS &&
                 effecter->path.find("PcoreDump") != std::string::npos)
        {
            pcoreDumpEffecter = effecter;
        }
    }

    for (auto sensor : terminus.stateSensors)
    {
        const std::vector<StateSetData>& declaredStateSets =
            std::get<std::vector<StateSetData>>(sensor->sensorInfo);
        if (oem_nvidia::OemRemoteDebugIntf::hasDebugStateSets(
                declaredStateSets, sensor->stateSets))
        {
            remoteDebugStateSensor = sensor;
            break;
        }
    }

    if (remoteDebugStateEffecter != nullptr ||
        remoteDebugNumericEffecter != nullptr ||
        remoteDebugStateSensor != nullptr)
    {
        if (remoteDebugStateEffecter == nullptr)
        {
            lg2::error("Cannot find remote debug state effecter");
        }

        if (remoteDebugNumericEffecter == nullptr)
        {
            lg2::error("Cannot find remote debug timeout effecter");
        }

        if (remoteDebugStateSensor == nullptr)
        {
            lg2::error("Cannot find remote debug state sensor");
        }
    }

    if (remoteDebugNumericEffecter && remoteDebugStateEffecter &&
        remoteDebugStateSensor)
    {
        auto& bus = pldm::utils::DBusHandler::getBus();
        auto remoteDebugIntf = std::make_unique<oem_nvidia::OemRemoteDebugIntf>(
            bus, remoteDebugStateEffecter->path.c_str(),
            remoteDebugStateEffecter, remoteDebugNumericEffecter,
            remoteDebugStateSensor);
        remoteDebugStateEffecter->oemIntfs.push_back(
            std::move(remoteDebugIntf));
    }

    if (staticPowerHintTemperatureEffecter != nullptr ||
        staticPowerHintWorkloadFactorEffecter != nullptr ||
        staticPowerHintCpuClockFrequencyEffecter != nullptr ||
        staticPowerHintPowerEstimationEffecter != nullptr)
    {
        if (staticPowerHintTemperatureEffecter == nullptr)
        {
            lg2::error("Cannot find static power hint Temperature effecter");
        }

        if (staticPowerHintWorkloadFactorEffecter == nullptr)
        {
            lg2::error("Cannot find static power hint WorkloadFactor effecter");
        }

        if (staticPowerHintCpuClockFrequencyEffecter == nullptr)
        {
            lg2::error(
                "Cannot find static power hint CpuClockFrequency effecter");
        }

        if (staticPowerHintPowerEstimationEffecter == nullptr)
        {
            lg2::error("Cannot find static power hint power effecter");
        }
    }

    // NumberOfCores is optional for legacy devices that don't expose the
    // effecter; the static power hint interface is still constructed without
    // it. The interface accepts a NumberOfCores argument from D-Bus callers
    // but silently ignores the value when no effecter is present.
    if (staticPowerHintTemperatureEffecter &&
        staticPowerHintWorkloadFactorEffecter &&
        staticPowerHintCpuClockFrequencyEffecter &&
        staticPowerHintPowerEstimationEffecter)
    {
        auto staticPowerHintPowerEstimation =
            std::make_shared<OemStaticPowerHintInft>(
                utils::DBusHandler().getBus(),
                staticPowerHintPowerEstimationEffecter->path.c_str(),
                staticPowerHintCpuClockFrequencyEffecter,
                staticPowerHintTemperatureEffecter,
                staticPowerHintWorkloadFactorEffecter,
                staticPowerHintNumberOfCoresEffecter,
                staticPowerHintPowerEstimationEffecter);
        staticPowerHintPowerEstimationEffecter->oemIntfs.push_back(
            std::move(staticPowerHintPowerEstimation));
    }

    if (pcoreDumpEffecter)
    {
        pcoreDumpEffecter->oemIntfs.push_back(
            std::make_shared<OemPCoreDumpIntf>(utils::DBusHandler().getBus(),
                                               pcoreDumpEffecter->path.c_str(),
                                               *pcoreDumpEffecter));
    }
}

std::shared_ptr<pldm_oem_energycount_numeric_sensor_value_pdr>
    parseOEMEnergyCountNumericSensorPDR(const std::vector<uint8_t>& vendorData)
{
    const uint8_t* ptr = vendorData.data();
    auto parsedPdr =
        std::make_shared<pldm_oem_energycount_numeric_sensor_value_pdr>();

    size_t expectedPDRSize =
        PLDM_PDR_OEM_ENERGYCOUNT_NUMERIC_SENSOR_PDR_MIN_LENGTH;
    if (vendorData.size() < expectedPDRSize)
    {
        lg2::error(
            "parseOEMEnergyCountNumericSensorPDR() Corrupted PDR, shorter than the minimum length, size={PDRSIZE}, min={MINSIZE}",
            "PDRSIZE", vendorData.size(), "MINSIZE", expectedPDRSize);
        return nullptr;
    }

    size_t count = (uint8_t*)(&parsedPdr->max_readable.value_u8) -
                   (uint8_t*)(&parsedPdr->terminus_handle);
    memcpy(&parsedPdr->terminus_handle, ptr, count);
    ptr += count;

    expectedPDRSize -=
        PLDM_PDR_OEM_ENERGYCOUNT_NUMERIC_SENSOR_PDR_VARIED_MIN_LENGTH;
    switch (parsedPdr->sensor_data_size)
    {
        case PLDM_SENSOR_DATA_SIZE_UINT8:
        case PLDM_SENSOR_DATA_SIZE_SINT8:
            expectedPDRSize += 2 * sizeof(uint8_t);
            break;
        case PLDM_SENSOR_DATA_SIZE_UINT16:
        case PLDM_SENSOR_DATA_SIZE_SINT16:
            expectedPDRSize += 2 * sizeof(uint16_t);
            break;
        case PLDM_SENSOR_DATA_SIZE_UINT32:
        case PLDM_SENSOR_DATA_SIZE_SINT32:
            expectedPDRSize += 2 * sizeof(uint32_t);
            break;
        case PLDM_SENSOR_DATA_SIZE_UINT64:
        case PLDM_SENSOR_DATA_SIZE_SINT64:
            expectedPDRSize += 2 * sizeof(uint64_t);
            break;
        default:
            break;
    }

    if (vendorData.size() < expectedPDRSize)
    {
        lg2::error(
            "parseOEMEnergyCountNumericSensorPDR() Corrupted PDR, too short for sensor data size {DATASIZE}, size={PDRSIZE}, expected={EXPECTEDSIZE}",
            "DATASIZE", parsedPdr->sensor_data_size, "PDRSIZE",
            vendorData.size(), "EXPECTEDSIZE", expectedPDRSize);
        return nullptr;
    }

    switch (parsedPdr->sensor_data_size)
    {
        case PLDM_SENSOR_DATA_SIZE_UINT8:
        case PLDM_SENSOR_DATA_SIZE_SINT8:
            parsedPdr->max_readable.value_u8 = utils::readLEValue<uint8_t>(ptr);
            parsedPdr->min_readable.value_u8 = utils::readLEValue<uint8_t>(ptr);
            break;
        case PLDM_SENSOR_DATA_SIZE_UINT16:
        case PLDM_SENSOR_DATA_SIZE_SINT16:
            parsedPdr->max_readable.value_u16 =
                utils::readLEValue<uint16_t>(ptr);
            parsedPdr->min_readable.value_u16 =
                utils::readLEValue<uint16_t>(ptr);
            break;
        case PLDM_SENSOR_DATA_SIZE_UINT32:
        case PLDM_SENSOR_DATA_SIZE_SINT32:
            parsedPdr->max_readable.value_u32 =
                utils::readLEValue<uint32_t>(ptr);
            parsedPdr->min_readable.value_u32 =
                utils::readLEValue<uint32_t>(ptr);
            break;
        case PLDM_SENSOR_DATA_SIZE_UINT64:
        case PLDM_SENSOR_DATA_SIZE_SINT64:
            parsedPdr->max_readable.value_u64 =
                utils::readLEValue<uint64_t>(ptr);
            parsedPdr->min_readable.value_u64 =
                utils::readLEValue<uint64_t>(ptr);
            break;
        default:
            break;
    }

    return parsedPdr;
}

static void setPortProtocol(StateSetEthIBPortLinkState* state,
                            std::string configPortProtocol,
                            EntityType portEntityType)
{
    if (configPortProtocol.length())
    {
        auto portProtocol =
            PortInfoIntf::convertPortProtocolFromString(configPortProtocol);
        state->setPortProtocolValue(portProtocol);
    }
    else
    {
        switch (portEntityType)
        {
            case PLDM_ENTITY_ETHERNET:
                state->setPortProtocolValue(PortProtocol::Ethernet);
                break;
            case PLDM_ENTITY_INFINIBAND:
                state->setPortProtocolValue(PortProtocol::InfiniBand);
                break;
            default:
                lg2::debug("Unsupported PortProtocol : {PORT_PROTOCOL}",
                           "PORT_PROTOCOL", std::to_string(portEntityType));
                break;
        }
    }
}

/** @brief Point this terminus' PCore dump trigger at the CPU package it dumps.
 *
 *  The generic association every numeric effecter carries lands wherever the
 *  PDR's entity type resolves to, which for this effecter is not an agreed
 *  contract and may be the board rather than the CPU. Add an explicit CPU edge
 *  so a consumer can walk from a processor to its dump trigger instead of
 *  matching on the device's auxiliary name.
 */
static exec::task<int> associatePCoreDumpToCpu(Terminus& terminus)
{
    // Find the trigger by type, the same way the 0xF2 event path identifies it.
    // Matching the auxiliary name again here would just add a second place for
    // a device-side rename to break.
    std::shared_ptr<NumericEffecter> pcoreDumpEffecter = nullptr;
    for (const auto& effecter : terminus.numericEffecters)
    {
        if (!effecter)
        {
            continue;
        }
        for (const auto& oemIntf : effecter->oemIntfs)
        {
            if (dynamic_cast<OemPCoreDumpIntf*>(oemIntf.get()))
            {
                pcoreDumpEffecter = effecter;
                break;
            }
        }
        if (pcoreDumpEffecter)
        {
            break;
        }
    }

    // No adapter attached means this terminus has no PCore dump trigger at all,
    // which is the normal case for most termini.
    if (!pcoreDumpEffecter || !pcoreDumpEffecter->hasAssociationIntf())
    {
        co_return PLDM_SUCCESS;
    }

    auto instance = terminus.getInstance();
    if (!instance)
    {
        lg2::error(
            "PCoreDump: no CPU instance for terminus {TID}, leaving the trigger unassociated",
            "TID", terminus.getTid());
        co_return PLDM_SUCCESS;
    }

    // Resolve against the inventory name rather than the entity hierarchy.
    // CPU_<N> is an Entity Manager and Redfish level name, so it is a stable
    // contract, unlike the device's own PDR naming.
    const std::string cpuName = "CPU_" + std::to_string(*instance);
    auto inventory = co_await utils::coGetSubTree(
        "/xyz/openbmc_project/inventory", 0,
        {"xyz.openbmc_project.Inventory.Item.Cpu"});

    std::string cpuPath;
    for (const auto& [objPath, serviceMap] : inventory)
    {
        if (sdbusplus::object_path(objPath).filename() == cpuName)
        {
            cpuPath = objPath;
            break;
        }
    }

    if (cpuPath.empty())
    {
        lg2::error(
            "PCoreDump: no inventory object {NAME} for terminus {TID}, leaving the trigger unassociated",
            "NAME", cpuName, "TID", terminus.getTid());
        co_return PLDM_SUCCESS;
    }

    pcoreDumpEffecter->setAssociation(withPCoreDumpCpuAssociation(
        pcoreDumpEffecter->getAssociation(), cpuPath));

    lg2::info("PCoreDump: associated {PATH} to {CPU}", "PATH",
              pcoreDumpEffecter->path, "CPU", cpuPath);

    co_return PLDM_SUCCESS;
}

/** @brief The name of @p sensor. */
static std::string holderName(NumericSensor& sensor)
{
    return sensor.getSensorName();
}

/** @brief The name of @p effecter. */
static std::string holderName(NumericEffecter& effecter)
{
    return effecter.effecterName;
}

/** @brief Whether @p holder (a sensor or effecter of @p terminus) is the one
 *         whose auxiliary name is @p auxName: its name is that name after
 *         the sensor name prefix of its entity type. None has an empty
 *         @p auxName. */
static bool hasRoleName(const Terminus& terminus, auto& holder,
                        const std::string& auxName)
{
    const uint16_t entityType = std::get<1>(holder.getEntityInfo());
    return !auxName.empty() &&
           holderName(holder) == terminus.sensorNameFor(entityType, auxName);
}

/** @brief The auxiliary name the SensorRoles of the PLDMDevice record of
 *         @p terminus give @p role; empty if they give it none. */
static std::string roleName(const Terminus& terminus, const std::string& role)
{
    const std::map<std::string, std::string>::const_iterator it =
        terminus.sensorRoles.find(role);
    return it == terminus.sensorRoles.end() ? std::string{} : it->second;
}

/** @brief Log, once per role and name, that none of @p holders (the sensors
 *         or the effecters of @p terminus) has the auxiliary name
 *         @p auxName that the PLDMDevice record gives @p role
 *         (hasRoleName()). */
static void warnIfNoRoleHolder(Terminus& terminus, const std::string& role,
                               const std::string& auxName, const auto& holders)
{
    if (auxName.empty() ||
        std::ranges::any_of(holders, [&](const auto& holder) {
            return hasRoleName(terminus, *holder, auxName);
        }))
    {
        return;
    }
    if (terminus.unmatchedSensorRoles.emplace(role, auxName).second)
    {
        lg2::warning("TID {TID}: no sensor or effecter has the auxiliary name "
                     "{NAME} that the PLDMDevice record gives role {ROLE}",
                     "TID", terminus.getTid(), "NAME", auxName, "ROLE", role);
    }
}

namespace
{

/** @brief Whether @p entity is a network port. */
bool isNetworkPort(const oem_nvidia::EntityId& entity)
{
    return entity.baseType() == PLDM_ENTITY_ETHERNET ||
           entity.baseType() == PLDM_ENTITY_INFINIBAND;
}

/** @brief A port channel: the Entity Association PDR of a Communication
 *         Channel entity that holds exactly one network port. It ties the
 *         port to what is plugged into it. */
struct PortChannel
{
    /** @brief Container ID of the association */
    pdr::ContainerID containerId;
    /** @brief Its network port */
    oem_nvidia::EntityId port;
    /** @brief Its other contained entities */
    std::vector<oem_nvidia::EntityId> others;
};

/** @brief The port channels of a terminus, ordered by container ID. */
std::vector<PortChannel> portChannels(const oem_nvidia::EntityTree& tree)
{
    std::vector<PortChannel> channels;
    for (const auto& [containerId, container] : tree)
    {
        if (container.entity.baseType() != PLDM_ENTITY_COMM_CHANNEL)
        {
            continue;
        }
        if (std::ranges::count_if(container.children, isNetworkPort) != 1)
        {
            continue;
        }
        PortChannel channel{
            containerId,
            *std::ranges::find_if(container.children, isNetworkPort),
            {}};
        std::ranges::remove_copy_if(container.children,
                                    std::back_inserter(channel.others),
                                    isNetworkPort);
        channels.push_back(std::move(channel));
    }
    return channels;
}

/** @brief The IDs of the containers that @p entity defines. */
std::set<pdr::ContainerID> containersOf(const oem_nvidia::EntityTree& tree,
                                        const oem_nvidia::EntityId& entity)
{
    std::set<pdr::ContainerID> ids;
    for (const auto& [containerId, container] : tree)
    {
        if (container.entity == entity)
        {
            ids.insert(containerId);
        }
    }
    return ids;
}

/** @brief The port that entity-manager gives the port entity @p port: the
 *         ID of the link-state sensor on that entity and the path of the
 *         associated_port association of its port info. Unset when no
 *         link-state sensor on the entity has such port info. */
std::optional<std::pair<SensorID, std::string>> portObjectOf(
    Terminus& terminus, const oem_nvidia::EntityId& port)
{
    for (const auto& candidate : terminus.stateSensors)
    {
        const auto& [entityInfo, stateSets] = candidate->sensorInfo;
        if (oem_nvidia::EntityId{entityInfo} != port)
        {
            continue;
        }
        if (!std::ranges::any_of(stateSets, [](const auto& stateSet) {
                return std::get<0>(stateSet) == PLDM_STATESET_ID_LINKSTATE;
            }))
        {
            continue;
        }
        auto portInfo = terminus.getSensorPortInfo(candidate->sensorId);
        if (portInfo == nullptr)
        {
            continue;
        }
        for (const auto& association : std::get<3>(*portInfo))
        {
            if (association.forward ==
                StateSetPresenceState::portAssociationForward)
            {
                return std::pair{candidate->sensorId, association.path};
            }
        }
    }
    return std::nullopt;
}

/** @brief Whether @p sensor is a plug sensor with a presence object. */
bool hasPresenceObject(const StateSensor& sensor)
{
    return std::ranges::any_of(sensor.stateSets, [](const auto& stateSet) {
        return dynamic_cast<StateSetPresenceState*>(stateSet.get()) != nullptr;
    });
}

/** @brief Whether a presence object of @p sensor carries a port binding. */
bool hasBoundPresenceObject(const StateSensor& sensor)
{
    return std::ranges::any_of(sensor.stateSets, [](const auto& stateSet) {
        const auto* presence =
            dynamic_cast<StateSetPresenceState*>(stateSet.get());
        return presence != nullptr && presence->isBoundToPort();
    });
}

/** @brief The entity by which the Entity Association PDRs of @p terminus
 *         know the plug of @p plugSensor.
 *
 *  That is the entity of the plug sensor whenever a record names it. A
 *  device may number the plug in its sensor PDR differently from its Entity
 *  Association PDRs, so that no record names the entity of the plug sensor.
 *  The plug is then the entity of the same type that the records hold in
 *  the container the sensor names, provided they hold exactly one there and
 *  no other plug sensor of the terminus is on an entity of that type in
 *  that container. Otherwise it stays the entity of the plug sensor. */
oem_nvidia::EntityId plugEntityOf(Terminus& terminus,
                                  const oem_nvidia::EntityTree& tree,
                                  const StateSensor& plugSensor)
{
    const oem_nvidia::EntityId plug{std::get<0>(plugSensor.sensorInfo)};
    if (std::ranges::any_of(tree, [&plug](const auto& record) {
            return record.second.entity == plug ||
                   record.second.children.contains(plug);
        }))
    {
        return plug;
    }
    const auto inPlugContainer = [&plug](const oem_nvidia::EntityId& entity) {
        return entity.type == plug.type &&
               entity.containerId == plug.containerId;
    };
    const auto* held = tree.children(plug.containerId);
    if (held == nullptr || std::ranges::count_if(*held, inPlugContainer) != 1)
    {
        return plug;
    }
    if (std::ranges::any_of(terminus.stateSensors, [&](const auto& other) {
            return other.get() != &plugSensor && hasPresenceObject(*other) &&
                   inPlugContainer(
                       oem_nvidia::EntityId{std::get<0>(other->sensorInfo)});
        }))
    {
        return plug;
    }
    const auto named = *std::ranges::find_if(*held, inPlugContainer);
    lg2::debug(
        "No Entity Association PDR names instance {INST} of container {CID}, the entity of plug sensor {SID} on TID {TID}; its plug is instance {NAMED}, the only entity of that type in the container",
        "INST", plug.instance, "CID", plug.containerId, "SID",
        plugSensor.sensorId, "TID", terminus.getTid(), "NAMED", named.instance);
    return named;
}

} // namespace

PlugPortBinding derivePlugPortBinding(Terminus& terminus,
                                      const StateSensor& plugSensor)
{
    PlugPortBinding binding;
    if (auto portInfo = terminus.getSensorPortInfo(plugSensor.sensorId);
        portInfo != nullptr)
    {
        // An associated_port entry names a port. It is published with the
        // reverse name of the port binding, whichever one it has, so that
        // the presence object counts as bound and is not listed among the
        // associated_port endpoints of the port.
        for (const auto& association : std::get<3>(*portInfo))
        {
            if (association.forward !=
                StateSetPresenceState::portAssociationForward)
            {
                lg2::warning(
                    "Ignoring the association {FORWARD}/{REVERSE} with {PATH} in the port info of plug sensor {SID} on TID {TID}: it names no port",
                    "FORWARD", association.forward, "REVERSE",
                    association.reverse, "PATH", association.path, "SID",
                    plugSensor.sensorId, "TID", terminus.getTid());
                continue;
            }
            if (std::ranges::none_of(binding.associations,
                                     [&association](const auto& bound) {
                                         return bound.path == association.path;
                                     }))
            {
                binding.associations.push_back(
                    {StateSetPresenceState::portAssociationForward,
                     StateSetPresenceState::portAssociationReverse,
                     association.path});
            }
        }
        if (!binding.associations.empty())
        {
            binding.configured = true;
            return binding;
        }
    }

    const oem_nvidia::EntityTree& tree =
        oem_nvidia::InventoryManager::get().entityTree(terminus.getTid());
    const std::set<pdr::ContainerID> plugContainers =
        containersOf(tree, plugEntityOf(terminus, tree, plugSensor));
    for (const PortChannel& channel : portChannels(tree))
    {
        if (!std::ranges::any_of(
                channel.others, [&plugContainers](const auto& entity) {
                    return plugContainers.contains(entity.containerId);
                }))
        {
            continue;
        }
        const auto port = portObjectOf(terminus, channel.port);
        if (!port)
        {
            continue;
        }
        binding.associations.push_back(
            {StateSetPresenceState::portAssociationForward,
             StateSetPresenceState::portAssociationReverse, port->second});
        binding.linkStateSensorIds.push_back(port->first);
        binding.channelIds.push_back(channel.containerId);
    }
    return binding;
}

/** @brief Publish @p associations on the presence objects of @p plugSensor
 *         in place of the published ones. A plug sensor with a bound
 *         presence object is read again after
 *         boundPlugSensorRefreshLimitInUsec.
 */
static void applyPlugPortBinding(
    StateSensor& plugSensor,
    const std::vector<dbus::PathAssociation>& associations)
{
    for (const auto& stateSet : plugSensor.stateSets)
    {
        auto* presence = dynamic_cast<StateSetPresenceState*>(stateSet.get());
        if (presence == nullptr)
        {
            continue;
        }
        presence->setPortBinding(associations);
        if (presence->isBoundToPort())
        {
            plugSensor.refreshLimitInUsec = boundPlugSensorRefreshLimitInUsec;
        }
    }
}

/** @brief Publish the port bindings of the plug sensors of @p terminus on
 *         their presence objects.
 *
 *  The binding a pass finds replaces the published one; a pass that finds
 *  none keeps it, as the entity-manager records may not be loaded at that
 *  moment.
 *
 *  The reverse name of the binding differs from associated_port, so the
 *  shared-memory selection of nvidiaUpdateAssociations() does not pick it
 *  up.
 */
static void updatePlugPortBindings(Terminus& terminus)
{
    for (const auto& sensor : terminus.stateSensors)
    {
        if (!hasPresenceObject(*sensor))
        {
            continue;
        }
        const auto binding = derivePlugPortBinding(terminus, *sensor);
        if (binding.associations.empty())
        {
            if (!hasBoundPresenceObject(*sensor))
            {
                lg2::debug(
                    "Plug sensor {SID} on TID {TID} is left unbound: no port found for its presence object",
                    "SID", sensor->sensorId, "TID", terminus.getTid());
            }
            continue;
        }
        applyPlugPortBinding(*sensor, binding.associations);
        if (binding.configured)
        {
            lg2::debug(
                "Applied the port info of plug sensor {SID} on TID {TID} to its presence object",
                "SID", sensor->sensorId, "TID", terminus.getTid());
            continue;
        }
        for (size_t i = 0; i < binding.channelIds.size(); ++i)
        {
            lg2::debug(
                "Bound the presence object of plug sensor {SID} on TID {TID} to the port of link-state sensor {LSID} through port channel {CID}",
                "SID", sensor->sensorId, "TID", terminus.getTid(), "LSID",
                binding.linkStateSensorIds[i], "CID", binding.channelIds[i]);
        }
    }
}

exec::task<int> nvidiaUpdateAssociations(Terminus& terminus)
{
    for (auto sensor : terminus.stateSensors)
    {
        auto& [entityInfo, stateSets] = sensor->sensorInfo;
        auto sensorPortInfo = terminus.getSensorPortInfo(sensor->sensorId);
        if (sensorPortInfo != NULL &&
            (std::get<1>(entityInfo) == PLDM_ENTITY_ETHERNET ||
             std::get<1>(entityInfo) == PLDM_ENTITY_INFINIBAND))
        {
            for (auto& stateSet : sensor->stateSets)
            {
                if (stateSet == nullptr)
                {
                    continue;
                }

                if (stateSet->getStateSetId() == PLDM_STATESET_ID_LINKSTATE)
                {
                    StateSetEthIBPortLinkState* ptr =
                        dynamic_cast<StateSetEthIBPortLinkState*>(
                            stateSet.get());

                    ptr->setPortTypeValue(get<0>(*sensorPortInfo));
                    setPortProtocol(ptr, std::get<1>(*sensorPortInfo),
                                    std::get<1>(entityInfo));

                    // convert MBps to Gbps then assign to maxSpeed
                    double maxSpeedInGbps =
                        (double)((get<2>(*sensorPortInfo) / 1000.0) * 8);
                    ptr->setMaxSpeedValue(maxSpeedInGbps);

                    std::vector<dbus::PathAssociation> associations =
                        get<3>(*sensorPortInfo);
                    ptr->addAssociation(associations);

                    for (const auto& association : associations)
                    {
                        if (association.forward == "associated_port" &&
                            association.reverse == "associated_port")
                        {
                            ptr->addSharedMemObjectPath(association.path);
                            break;
                        }
                    }

                    if (terminus.switchBandwidthSensor &&
                        !ptr->isDerivedSensorAssociated())
                    {
                        ptr->associateDerivedSensor(
                            terminus.switchBandwidthSensor);
                        terminus.switchBandwidthSensor->updateMaxBandwidth(
                            maxSpeedInGbps);
                        terminus.switchBandwidthSensor->addAssociatedSensorID(
                            sensor->sensorId);
                    }
                }
            }
        }
        else if (std::get<1>(entityInfo) == PLDM_ENTITY_MEMORY_CONTROLLER)
        {
            for (auto& stateSet : sensor->stateSets)
            {
                if (stateSet == nullptr)
                {
                    continue;
                }

                if (stateSet->getStateSetId() == PLDM_STATESET_ID_PERFORMANCE)
                {
                    // Walk up entity tree to find the Processor I/O Module
                    // ancestor and use its instance as the ProcessorModule
                    // index. On multi-terminus platforms (e.g. vr-nvl-hmc), PDR
                    // instances are all 0 so getInstance() provides the correct
                    // override. On single-terminus platforms (e.g.
                    // gb200nvl-hmc), the PDR itself has distinct instances per
                    // Proc I/O Module.
                    std::optional<uint16_t> procModuleInstance;
                    if (const auto* module =
                            oem_nvidia::InventoryManager::get()
                                .entityTree(terminus.getTid())
                                .ancestor(oem_nvidia::EntityId{entityInfo},
                                          PLDM_ENTITY_PROC_IO_MODULE))
                    {
                        procModuleInstance = terminus.getInstance().value_or(
                            module->id.instance);
                    }

                    if (!procModuleInstance)
                    {
                        lg2::error(
                            "Cannot find ProcessorModule for memory performance sensor on TID {TID}",
                            "TID", terminus.getTid());
                        // Without a Processor I/O Module ancestor there is no
                        // stable ProcessorModule index to build associations
                        // from, so skip this sensor instead of dereferencing a
                        // missing instance.
                        continue;
                    }

                    std::string prefix =
                        "ProcessorModule_" +
                        std::to_string(*procModuleInstance) + "_Memory_";

                    auto getSubTreeResponse = co_await utils::coGetSubTree(
                        "/xyz/openbmc_project/inventory", 0,
                        {"xyz.openbmc_project.Inventory.Item.Dimm"});

                    std::vector<dbus::PathAssociation> assocs;
                    for (const auto& [objPath, mapperServiceMap] :
                         getSubTreeResponse)
                    {
                        sdbusplus::object_path path(objPath);
                        std::string filename = path.filename();
                        if (filename.starts_with(prefix))
                        {
                            assocs.push_back({"memory", "all_states", objPath});
                        }
                    }

                    stateSet->setAssociation(assocs);
                }
            }
        }

        auto sensorEventInfo = terminus.getSensorEventInfo(sensor->sensorId);
        if (sensorEventInfo)
        {
            sensor->updateSensorEventInfo(sensorEventInfo);
        }
    }

    updatePlugPortBindings(terminus);

    const std::string cpuPrimaryTempSensor =
        roleName(terminus, pldm::em_device::primaryTemperatureSensor);
    warnIfNoRoleHolder(terminus, pldm::em_device::primaryTemperatureSensor,
                       cpuPrimaryTempSensor, terminus.numericSensors);
    for (auto sensor : terminus.numericSensors)
    {
        auto sensorEventInfo = terminus.getSensorEventInfo(sensor->sensorId);
        if (sensorEventInfo)
        {
            sensor->updateSensorEventInfo(sensorEventInfo);
        }

        if (!hasRoleName(terminus, *sensor, cpuPrimaryTempSensor) ||
            !sensor->associationDefinitionsIntf)
        {
            continue;
        }

        auto assocs = sensor->associationDefinitionsIntf->associations();
        bool updateRequired = false;
        const auto count = assocs.size();
        for (size_t i = 0; i < count; ++i)
        {
            const auto& [fwd, rev, path] = assocs[i];
            if (fwd == "chassis" && rev == "all_sensors")
            {
                assocs.emplace_back(std::make_tuple(
                    "chassis", "primary_temperature_sensor", path));
                updateRequired = true;
            }
        }
        if (updateRequired)
        {
            sensor->associationDefinitionsIntf->associations(assocs);
        }
    }

    // Add primary_power_sensor association for the CPU EnforcedEDPc
    // numeric sensor, pointing at the non-HGX CPU inventory path that the
    // generic layer has already associated via chassis/all_sensors.
    const std::string cpuPrimaryPowerSensor =
        roleName(terminus, pldm::em_device::primaryPowerSensor);
    warnIfNoRoleHolder(terminus, pldm::em_device::primaryPowerSensor,
                       cpuPrimaryPowerSensor, terminus.numericSensors);
    for (auto sensor : terminus.numericSensors)
    {
        if (!hasRoleName(terminus, *sensor, cpuPrimaryPowerSensor) ||
            !sensor->associationDefinitionsIntf)
        {
            continue;
        }

        auto assocs = sensor->associationDefinitionsIntf->associations();
        bool updateRequired = false;
        const auto count = assocs.size();
        for (size_t i = 0; i < count; ++i)
        {
            const auto& [fwd, rev, path] = assocs[i];
            if (fwd != "chassis" || rev != "all_sensors")
            {
                continue;
            }
            const auto slash = path.rfind('/');
            const std::string_view base =
                (slash == std::string::npos)
                    ? std::string_view{path}
                    : std::string_view{path}.substr(slash + 1);
            if (base.starts_with("HGX_"))
            {
                continue;
            }
            std::tuple<std::string, std::string, std::string> newAssoc{
                "chassis", "primary_power_sensor", path};
            if (std::find(assocs.begin(), assocs.end(), newAssoc) ==
                assocs.end())
            {
                assocs.emplace_back(std::move(newAssoc));
                updateRequired = true;
            }
        }
        if (updateRequired)
        {
            sensor->associationDefinitionsIntf->associations(assocs);
        }
    }

    // Add primary_cpupower_sensor association for the CPU power-reading
    // numeric sensor (e.g. CpuPower). Mirror the chassis/all_sensors
    // tuples already present on the matching sensor so the reverse
    // association resolves from every chassis that already lists the
    // sensor. bmcweb consumes chassisPath/primary_cpupower_sensor to
    // pick the DataSourceUri for Redfish PowerWatts under
    // /Systems/.../Processors/CPU_x/EnvironmentMetrics, the same way
    // primary_temperature_sensor drives TemperatureCelsius.
    const std::string cpuPrimaryCpupowerSensor =
        roleName(terminus, pldm::em_device::primaryCpupowerSensor);
    warnIfNoRoleHolder(terminus, pldm::em_device::primaryCpupowerSensor,
                       cpuPrimaryCpupowerSensor, terminus.numericSensors);
    for (auto sensor : terminus.numericSensors)
    {
        if (!hasRoleName(terminus, *sensor, cpuPrimaryCpupowerSensor) ||
            !sensor->associationDefinitionsIntf)
        {
            continue;
        }

        auto assocs = sensor->associationDefinitionsIntf->associations();
        bool updateRequired = false;
        const auto count = assocs.size();
        for (size_t i = 0; i < count; ++i)
        {
            const auto& [fwd, rev, path] = assocs[i];
            if (fwd == "chassis" && rev == "all_sensors")
            {
                std::tuple<std::string, std::string, std::string> newAssoc{
                    "chassis", "primary_cpupower_sensor", path};
                if (std::find(assocs.begin(), assocs.end(), newAssoc) ==
                    assocs.end())
                {
                    assocs.emplace_back(std::move(newAssoc));
                    updateRequired = true;
                }
            }
        }
        if (updateRequired)
        {
            sensor->associationDefinitionsIntf->associations(assocs);
        }
    }

    const std::string cpuPrimaryPowerControl =
        roleName(terminus, pldm::em_device::primaryPowerControl);
    warnIfNoRoleHolder(terminus, pldm::em_device::primaryPowerControl,
                       cpuPrimaryPowerControl, terminus.numericEffecters);
    for (auto effecter : terminus.numericEffecters)
    {
        if (!hasRoleName(terminus, *effecter, cpuPrimaryPowerControl) ||
            !effecter->hasAssociationIntf())
        {
            continue;
        }

        auto assocs = effecter->getAssociation();
        bool updateRequired = false;
        const auto count = assocs.size();
        for (size_t i = 0; i < count; ++i)
        {
            const auto& [fwd, rev, path] = assocs[i];
            if (fwd == "chassis" && rev == "power_controls")
            {
                assocs.emplace_back(
                    std::make_tuple("chassis", "primary_power_control", path));
                updateRequired = true;
            }
        }
        if (updateRequired)
        {
            effecter->setAssociation(assocs);
        }
    }

    // PCIe root-port link-control effecters (PCIeRPLinkCtrl) live on a PCI
    // Express Bus entity that has no inventory item of its own, so the
    // generic association pass leaves them unassociated. Resolve each to
    // the CPU package the bus belongs to — the Processor entity that is the
    // container or a sibling in the same Processor I/O Module — and publish
    // the pcie_link_controls chassis association consumed by bmcweb.
    constexpr std::string_view pcieRpLinkCtrl("PCIeRPLinkCtrl");
    for (auto effecter : terminus.numericEffecters)
    {
        if (!effecter->hasAssociationIntf())
        {
            continue;
        }
        sdbusplus::object_path effecterObjPath(effecter->path);
        if (effecterObjPath.filename().find(pcieRpLinkCtrl) ==
            std::string::npos)
        {
            continue;
        }

        auto entityInfo = effecter->getEntityInfo();
        const auto& containerId = std::get<0>(entityInfo);
        // The CPU that is the container, else the first CPU of the
        // containing ProcessorModule, mirroring the SYS_BUS sensors.
        auto cpuPaths = oem_nvidia::InventoryManager::get().processorInventory(
            terminus.getTid(), containerId);

        if (!cpuPaths.empty())
        {
            std::vector<std::tuple<std::string, std::string, std::string>>
                assocs;
            assocs.reserve(cpuPaths.size());
            for (const auto& path : cpuPaths)
            {
                assocs.emplace_back("chassis", "pcie_link_controls", path);
            }
            effecter->setAssociation(assocs);
        }
    }

    co_await associatePCoreDumpToCpu(terminus);

    co_return PLDM_SUCCESS;
}

} // namespace nvidia
} // namespace platform_mc
} // namespace pldm
