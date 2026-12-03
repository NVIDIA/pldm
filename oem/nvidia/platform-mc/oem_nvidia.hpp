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

#include "libpldm/oem/nvidia/energy_count_numeric_sensor_oem.h"

#include "common/types.hpp"
#include "oem/nvidia/platform-mc/derived_sensor/switchBandwidthSensor.hpp"
#include "platform-mc/oem_base.hpp"
#include "requester/handler.hpp"

#include <sdbusplus/server/object.hpp>
#include <sdeventplus/event.hpp>
#include <xyz/openbmc_project/State/Decorator/Persistence/server.hpp>
#include <xyz/openbmc_project/State/Decorator/SecureState/server.hpp>

#include <coroutine>
#include <string>
#include <vector>

using namespace pldm::pdr;

namespace pldm
{
namespace platform_mc
{

class StateSensor;
class Terminus;

namespace nvidia
{

constexpr VendorIANA NvidiaIana = 0x1647;

enum class NvidiaOemPdrType : uint8_t
{
    NVIDIA_OEM_PDR_TYPE_EFFECTER_POWERCAP = 1,
    NVIDIA_OEM_PDR_TYPE_EFFECTER_STORAGE = 2,
    NVIDIA_OEM_PDR_TYPE_SENSOR_ENERGYCOUNT = 3
};

struct nvidia_oem_pdr
{
    uint16_t terminus_handle;
    uint8_t oem_pdr_type;
} __attribute__((packed));

enum class OemPowerCapPersistence : uint8_t
{
    OEM_POWERCAP_TDP_VOLATILE,
    OEM_POWERCAP_TDP_NONVOLATILE,
    OEM_POWERCAP_EDPP_VOLATILE,
    OEM_POWERCAP_EDPP_NONVOLATILE
};

enum class OemStorageSecureState : uint8_t
{
    OEM_STORAGE_NONSECURE_VARIABLE,
    OEM_STORAGE_SECURE_VARIABLE
};

struct nvidia_oem_effecter_powercap_pdr
{
    uint16_t terminus_handle;
    uint8_t oem_pdr_type;
    uint8_t oem_effecter_powercap;
    uint16_t associated_effecterid;
} __attribute__((packed));

struct nvidia_oem_effecter_storage_pdr
{
    uint16_t terminus_handle;
    uint8_t oem_pdr_type;
    uint8_t oem_effecter_storage;
    uint16_t associated_effecterid;
} __attribute__((packed));

using namespace sdbusplus;
using PersistenceIntf = sdbusplus::server::object_t<
    sdbusplus::xyz::openbmc_project::State::Decorator::server::Persistence>;
using SecureStateIntf = sdbusplus::server::object_t<
    sdbusplus::xyz::openbmc_project::State::Decorator::server::SecureState>;

class OemPersistenceIntf : public OemIntf, public PersistenceIntf
{
  public:
    OemPersistenceIntf(sdbusplus::bus_t& bus, const char* path) :
        PersistenceIntf(bus, path)
    {}
};

class OemStorageIntf : public OemIntf, public SecureStateIntf
{
  public:
    OemStorageIntf(sdbusplus::bus_t& bus, const char* path) :
        SecureStateIntf(bus, path)
    {}
};

void nvidiaInitTerminus(Terminus& terminus);

std::shared_ptr<pldm_oem_energycount_numeric_sensor_value_pdr>
    parseOEMEnergyCountNumericSensorPDR(const std::vector<uint8_t>& pdrData);

exec::task<int> nvidiaUpdateAssociations(Terminus& terminus);

/** @brief Port binding of a plug sensor */
struct PlugPortBinding
{
    /** @brief The associations to publish on the presence object, one
     *         ("associated_port", "module_presence", <port>) per port: the
     *         ports the port info of the plug sensor itself names, or the
     *         ports its port channels give; empty when the plug sensor
     *         cannot be bound */
    std::vector<dbus::PathAssociation> associations;
    /** @brief The link-state sensors whose port info names the ports of the
     *         plug, one per port and ordered as channelIds; empty when the
     *         plug sensor is configured or no port was found */
    std::vector<SensorID> linkStateSensorIds;
    /** @brief Container IDs of the port channels that tie the plug to the
     *         ports of linkStateSensorIds, in ascending order */
    std::vector<pdr::ContainerID> channelIds;
    /** @brief Whether the ports are those of the port info of the plug
     *         sensor itself, which take the place of the ports of its
     *         channels */
    bool configured = false;
};

/** @brief Port binding of a plug sensor: the ports that the port info
 *         configured for the plug sensor itself names
 *         (Terminus::getSensorPortInfo()) when it names any, otherwise the
 *         ports that the Entity Association PDRs of its terminus tie to the
 *         plug.
 *
 *  An association of the port info with the forward name associated_port
 *  names a port, whichever reverse name it has; a port it names twice is
 *  taken once. Any other association of the port info is logged and left
 *  out.
 *
 *  A port channel is the Entity Association PDR of a Communication Channel
 *  entity (the logical bit of the entity type is ignored) that holds exactly
 *  one network port (Ethernet or InfiniBand). The association type is not
 *  considered.
 *
 *  The ports of a plug sensor are the ports of every port channel that
 *  holds, besides its port, an entity in a container the plug entity
 *  defines, such as the cable of the plug. The plug entity is the entity of
 *  the plug sensor: type, instance and container ID as the sensor names
 *  them. When no Entity Association PDR names that entity, the plug entity
 *  is the entity of the same type that the records hold in the container
 *  the sensor names, provided they hold exactly one there and no other plug
 *  sensor of the terminus is on an entity of that type in that container.
 *  Several channels can hold such an entity, as one cage can serve several
 *  ports; the plug sensor is bound to the port of each.
 *
 *  The port of a channel is named by the state sensor with a Link State
 *  state set on the port entity, with the type, instance and container ID
 *  the channel gives it: the associated_port association of that sensor's
 *  port info is the port. A port without such a sensor, or whose sensor has
 *  no port info, adds nothing to the binding.
 *
 *  @param[in] terminus - terminus owning the plug sensor
 *  @param[in] plugSensor - the plug sensor
 *  @return the binding; its association list is empty when none was found
 */
PlugPortBinding derivePlugPortBinding(Terminus& terminus,
                                      const StateSensor& plugSensor);

/** @brief Refresh limit of a plug sensor whose presence object is bound to
 *         a port: the sensor is read again after this time, so that a
 *         module insertion or removal reaches the port within seconds
 *         without an event from the device. Other state sensors keep the
 *         rr-refresh-limit default. */
inline constexpr uint64_t boundPlugSensorRefreshLimitInUsec = 3'000'000;

} // namespace nvidia
} // namespace platform_mc
} // namespace pldm
