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
#include "state_set.hpp"

#ifdef OEM_NVIDIA
#include "oem/nvidia/platform-mc/remoteDebug.hpp"
#include "oem/nvidia/platform-mc/state_set/cpuDiagnosticsRefresh.hpp"
#include "oem/nvidia/platform-mc/state_set/memoryPerformance.hpp"
#include "oem/nvidia/platform-mc/state_set/memorySpareChannel.hpp"
#include "oem/nvidia/platform-mc/state_set/nvlink.hpp"
#include "oem/nvidia/platform-mc/state_set/processorPowerBreak.hpp"
#endif
#include "libpldm/entity.h"
#include "libpldm/platform.h"

#include "state_effecter.hpp"
#include "state_sensor.hpp"
#include "state_set/clearNonVolatileVariables.hpp"
#include "state_set/ethIBPortLinkState.hpp"
#include "state_set/healthState.hpp"
#include "state_set/pciePortLinkState.hpp"
#include "state_set/performance.hpp"
#include "state_set/powerSupplyInput.hpp"
#include "state_set/presenceState.hpp"
#include "state_set/processorOsStates.hpp"

namespace pldm
{
namespace platform_mc
{

std::unique_ptr<StateSet> StateSetCreator::createSensor(
    uint16_t stateSetId, uint8_t compId, std::string& path,
    dbus::PathAssociation& stateAssociation, StateSensor* sensor)
{
    if (!sensor)
    {
        return nullptr;
    }

    auto& [containerId, entityType,
           entityInstance] = std::get<0>(sensor->sensorInfo);

#ifdef OEM_NVIDIA
    if (stateSetId == PLDM_STATESET_ID_PRESENCE &&
        (entityType == PLDM_ENTITY_PROC ||
         entityType == PLDM_ENTITY_MEMORY_CONTROLLER))
    {
        return std::make_unique<StateSetMemorySpareChannel>(
            stateSetId, compId, path, stateAssociation, *sensor);
    }
    else if ((stateSetId == PLDM_NVIDIA_OEM_STATE_SET_NVLINK ||
              stateSetId == PLDM_NVIDIA_OEM_STATE_SET_CLINK) &&
             entityType == PLDM_ENTITY_SYS_BUS)
    {
        return std::make_unique<oem_nvidia::StateSetNvlink>(
            stateSetId, path, stateAssociation, *sensor);
    }
    else if (stateSetId == PLDM_NVIDIA_OEM_STATE_SET_DEBUG_STATE)
    {
        return std::make_unique<oem_nvidia::StateSetDebugState>(
            stateSetId, compId, path, stateAssociation, nullptr);
    }
    else if (stateSetId == PLDM_STATESET_ID_PERFORMANCE &&
             entityType == PLDM_ENTITY_MEMORY_CONTROLLER)
    {
        return std::make_unique<StateSetMemoryPerformance>(
            stateSetId, compId, path, stateAssociation);
    }
    else if (stateSetId == PLDM_STATESET_ID_PERFORMANCE &&
             entityType == PLDM_ENTITY_PROC &&
             ((sensor->sensorId & STATE_SENSOR_ID_MASK) ==
              STATE_SENSOR_CPU_POWER_BREAK))
    {
        return std::make_unique<StateSetProcessorPowerBreak>(
            stateSetId, compId, path, stateAssociation, *sensor);
    }
#endif

    if (stateSetId == PLDM_STATESET_ID_PERFORMANCE &&
        entityType == PLDM_ENTITY_PROC)
    {
        return std::make_unique<StateSetPerformance>(stateSetId, compId, path,
                                                     stateAssociation, *sensor);
    }
    else if (stateSetId == PLDM_STATESET_ID_POWERSUPPLY)
    {
        return std::make_unique<StateSetPowerSupplyInput>(
            stateSetId, compId, path, stateAssociation, *sensor);
    }
    else if (stateSetId == PLDM_STATESET_ID_LINKSTATE &&
             entityType == PLDM_ENTITY_PCI_EXPRESS_BUS)
    {
        return std::make_unique<StateSetPciePortLinkState>(
            stateSetId, compId, path, stateAssociation, *sensor);
    }
    else if (stateSetId == PLDM_STATESET_ID_BOOT_REQUEST)
    {
        return std::make_unique<StateSetClearNonvolatileVariable>(
            stateSetId, compId, path, stateAssociation, nullptr);
    }
    else if (stateSetId == PLDM_STATESET_ID_LINKSTATE &&
             (entityType == PLDM_ENTITY_ETHERNET ||
              entityType == PLDM_ENTITY_INFINIBAND))
    {
        return std::make_unique<StateSetEthIBPortLinkState>(
            stateSetId, compId, path, stateAssociation, entityInstance);
    }
    else if (stateSetId == PLDM_STATESET_ID_HEALTHSTATE)
    {
        return std::make_unique<StateSetHealthState>(stateSetId, compId, path,
                                                     stateAssociation);
    }
    else if (stateSetId == PLDM_STATESET_ID_PRESENCE &&
             StateSetPresenceState::isTransceiverCageEntity(entityType))
    {
        // Presence of a transceiver cage entity, keyed on state set and
        // entity type only. Processor and memory-controller presence is
        // handled by the OEM branch above; presence on other entity types
        // creates no object.
        return std::make_unique<StateSetPresenceState>(stateSetId, compId, path,
                                                       stateAssociation);
    }
    else if (stateSetId == PLDM_STATE_SET_EMBEDDED_PROCESSOR_OS_STATES)
    {
        return std::make_unique<StateSetProcessorOsStates>(
            stateSetId, compId, path, stateAssociation);
    }

    lg2::error(
        "State Sensor PDR Info, Composite ID:{COMPID} Set ID is unknown Id:{STATESETID}.",
        "COMPID", compId, "STATESETID", stateSetId);
    return nullptr;
}

std::unique_ptr<StateSet> StateSetCreator::createEffecter(
    uint16_t stateSetId, uint8_t compId, std::string& path,
    dbus::PathAssociation& stateAssociation, StateEffecter* effecter)
{
    if (effecter == nullptr)
    {
        lg2::error(
            "Invalid State Effecter Parameter, Set ID is : {STATESETID}.",
            "STATESETID", stateSetId);
        return nullptr;
    }

    if (stateSetId == PLDM_STATESET_ID_BOOT_REQUEST)
    {
        return std::make_unique<StateSetClearNonvolatileVariable>(
            stateSetId, compId, path, stateAssociation, effecter);
    }
#ifdef OEM_NVIDIA
    else if (stateSetId == PLDM_NVIDIA_OEM_STATE_SET_DEBUG_STATE)
    {
        return std::make_unique<oem_nvidia::StateSetDebugState>(
            stateSetId, compId, path, stateAssociation, effecter);
    }
    else if (stateSetId ==
             oem_nvidia::PLDM_NVIDIA_OEM_STATE_SET_CPU_DIAG_REFRESH)
    {
        // LinkBWTelemetry effecters are driven periodically (every 30s) so
        // SatMC collects PCIe link BW and emits the 0xF4 event; other
        // CpuDiagnostics refreshers remain on-demand.
        const bool autoRefresh =
            path.find("LinkBWTelemetry") != std::string::npos;
        return std::make_unique<oem_nvidia::StateSetCpuDiagnosticsRefresh>(
            stateSetId, compId, path, stateAssociation, effecter, autoRefresh);
    }
#endif
    else
    {
        lg2::error(
            "State Effecter PDR Info, Composite ID:{COMPID} Set ID is unknown Id: {STATESETID}.",
            "COMPID", compId, "STATESETID", stateSetId);
        return nullptr;
    }
}

} // namespace platform_mc
} // namespace pldm
