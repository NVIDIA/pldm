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
#pragma once

#include <com/nvidia/Telemetry/Nst/Device/server.hpp>
#include <sdbusplus/bus.hpp>
#include <sdbusplus/server/manager.hpp>
#include <sdbusplus/server/object.hpp>
#include <tal.hpp>

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

/**
 * NST device read-out on pldmd's own D-Bus tree.
 *
 * The nvidia-tal NST module reports what it has registered for each device
 * (tal::nst::DeviceReadout: URN, detail as sent, sensor ids, announced
 * knobs) and serves nothing on D-Bus itself. The producer publishes that
 * read-out as one com.nvidia.Telemetry.Nst.Device object per
 * device (SchemaId, DeviceUUIDv8, DeviceId, SensorIds, SensorPeriods,
 * Knobs) on its own service; a Redfish layer finds the objects by interface
 * through the object mapper, any service, any path, and composes the NST
 * SensorManifest and KnobManifest views from them.
 *
 * Placement in pldmd. The rule says: on the device's inventory object when
 * the producer owns one, otherwise under
 * /xyz/openbmc_project/telemetry/nst/devices/<uuidv8 with '-' as '_'>.
 * pldmd owns no inventory object for a terminus: platform-mc finds the
 * CPU's inventory through the mapper (Terminus::scanInventories,
 * checkDeviceInventory, the interfacesAdded match on
 * /xyz/openbmc_project/inventory) and associates its sensor, effecter and
 * PCIe port objects to it; the object itself belongs to entity-manager or
 * nvidiainfo. So the second form applies: one object per device under
 * xyz.openbmc_project.PLDM, keyed by the device URN text, with an
 * ObjectManager at /xyz/openbmc_project/telemetry/nst so the mapper learns
 * of objects that appear after pldmd started.
 *
 * Threads. The module delivers every change through the LoopPost given at
 * subscription (nst::loopPost(), the same poster the knob Apply uses), so
 * apply() runs on pldmd's sd_event loop and nothing here is locked. No
 * D-Bus call is made: the objects are served, never read.
 */
namespace pldm::platform_mc::nst
{

/** The root the read-out objects hang from, and the ObjectManager path. */
inline constexpr std::string_view kReadoutRoot =
    "/xyz/openbmc_project/telemetry/nst";

/** The object path of the read-out of one device: kReadoutRoot +
 *  "/devices/" + the device URN text (Device.DeviceUUIDv8) with every '-'
 *  written as '_' (a D-Bus path element allows [A-Za-z0-9_] only); any
 *  other character is written as '_' too. Empty for an empty URN. */
std::string readoutObjectPath(std::string_view deviceUuidv8);

/** The sensor periods of a read-out as one journal text: "<id>:<ms>" per
 *  sensor in sensorIds order, space separated ("1:249 9:30000"); a period
 *  pldmd did not state reads 0. Device.SensorPeriods carries the same
 *  pairs; the journal line shows them without a D-Bus or Redfish client. */
std::string sensorPeriodsText(const tal::nst::DeviceReadout& readout);

/** Resolves a read-out identity (the terminus position text "CPU_<n>" pldmd
 *  puts on its records) to the terminus name, nullopt when no terminus
 *  carries it.
 *  Used to refuse a read-out pldmd never produced; never for the path. */
using IdentityResolver =
    std::function<std::optional<std::string>(std::string_view identity)>;

using ReadoutIntf = sdbusplus::server::object_t<
    sdbusplus::server::com::nvidia::telemetry::nst::Device>;

/** One published device: its path and the object serving the interface. */
struct ReadoutObject
{
    std::string identity;
    std::string path;
    std::unique_ptr<ReadoutIntf> object;
    /** the periods last written to the journal for this device */
    std::vector<uint32_t> sensorPeriodsMs{};
};

/** What one apply() did; the test pins the coalescing rule with it. */
struct ReadoutChange
{
    enum class Kind
    {
        Skipped,   /**< unknown identity, empty URN, or removal of an
                    *   unpublished device: no object touched */
        Created,   /**< object created; one InterfacesAdded with every
                    *   property, no PropertiesChanged */
        Unchanged, /**< every property equal: no signal */
        Updated,   /**< the six setters run with their signal skipped,
                    *   then one PropertiesChanged naming what changed */
        Removed    /**< object destroyed: one InterfacesRemoved */
    };
    Kind kind = Kind::Skipped;
    /** the property names in the one PropertiesChanged signal */
    std::vector<std::string> changed;
};

/**
 * Publishes the NST read-out of every device pldmd registered, one
 * sdbusplus object per device under kReadoutRoot. Create it once per
 * process after SharedMemoryManager::initTALNamespace (the module drops a
 * subscription made before it) and call subscribe(); the callback is bound
 * weakly, so a change posted after the publisher is gone is dropped.
 */
class ReadoutPublisher
{
  public:
    /** @param bus - pldmd's bus; the objects are served on it
     *  @param resolver - identity to terminus name; a read-out whose identity
     *         no terminus carries is logged once and skipped */
    ReadoutPublisher(sdbusplus::bus_t& bus, IdentityResolver resolver);
    ~ReadoutPublisher();
    ReadoutPublisher(const ReadoutPublisher&) = delete;
    ReadoutPublisher& operator=(const ReadoutPublisher&) = delete;

    /** Subscribe to the module's read-out changes, delivered on pldmd's loop
     *  through nst::loopPost(). One subscriber per process. The current
     *  devices are replayed on subscription. Throws when the loop poster
     *  cannot be created (its first use creates it); nothing is subscribed
     *  then. */
    void subscribe();

    /** The callback body: create, update or destroy the object of one
     *  device. Public for the unit test, which hands in a fake read-out. */
    ReadoutChange apply(const tal::nst::DeviceReadout& readout,
                        bool removed) noexcept;

    /** The published object of an identity; nullptr when none. */
    const ReadoutObject* find(std::string_view identity) const;
    /** Published devices. */
    size_t size() const;
    /** Identities refused so far (each logged once). */
    size_t skippedIdentities() const;

  private:
    struct State;
    std::shared_ptr<State> state;
};

} // namespace pldm::platform_mc::nst
