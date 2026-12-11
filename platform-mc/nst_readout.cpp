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
#include "nst_readout.hpp"

#include "nst_rule.hpp"

#include <phosphor-logging/lg2.hpp>
#include <sdbusplus/message.hpp>

#include <algorithm>
#include <map>
#include <tuple>
#include <utility>
#include <variant>

namespace pldm::platform_mc::nst
{

namespace
{

using DeviceIntf = sdbusplus::server::com::nvidia::telemetry::nst::Device;
using KnobTuple = std::tuple<std::string, uint32_t>;
using PeriodTuple = std::tuple<int32_t, uint32_t>;

std::vector<KnobTuple> knobTuples(const std::vector<tal::nst::KnobReadout>& in)
{
    std::vector<KnobTuple> out;
    out.reserve(in.size());
    for (const auto& knob : in)
    {
        out.emplace_back(knob.type, knob.locatorIndex);
    }
    return out;
}

/** The value of one read-out property as PropertiesChanged carries it. */
using PropertyValue =
    std::variant<uint32_t, std::string, std::vector<int32_t>,
                 std::vector<PeriodTuple>, std::vector<KnobTuple>>;

/** Device.SensorPeriods: (sensor id, period in ms) for every sensor of
 *  the read-out, in sensorIds order. The module hands the two lists over
 *  in step; an id it gave no period for reads 0 (not stated). */
std::vector<PeriodTuple> periodTuples(const tal::nst::DeviceReadout& readout)
{
    std::vector<PeriodTuple> out;
    out.reserve(readout.sensorIds.size());
    for (size_t i = 0; i < readout.sensorIds.size(); ++i)
    {
        out.emplace_back(readout.sensorIds[i],
                         i < readout.sensorPeriodsMs.size()
                             ? readout.sensorPeriodsMs[i]
                             : 0);
    }
    return out;
}
using ChangedProperties = std::map<std::string, PropertyValue>;

/** One org.freedesktop.DBus.Properties.PropertiesChanged signal naming
 *  every changed property of the object: the coalesced form of what the
 *  setters would have sent one by one. Nothing invalidated. */
void emitPropertiesChanged(sdbusplus::bus_t& bus, const std::string& path,
                           const char* interface,
                           const ChangedProperties& changed)
{
    if (changed.empty())
    {
        return;
    }
    auto signal = bus.new_signal(
        path.c_str(), "org.freedesktop.DBus.Properties", "PropertiesChanged");
    signal.append(std::string(interface), changed, std::vector<std::string>{});
    signal.signal_send();
}

} // namespace

std::string readoutObjectPath(std::string_view deviceUuidv8)
{
    if (deviceUuidv8.empty())
    {
        return {};
    }
    std::string path(kReadoutRoot);
    path += "/devices/";
    for (const char c : deviceUuidv8)
    {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9');
        path += ok ? c : '_';
    }
    return path;
}

std::string sensorPeriodsText(const tal::nst::DeviceReadout& readout)
{
    std::string text;
    const size_t count =
        std::min(readout.sensorIds.size(), readout.sensorPeriodsMs.size());
    for (size_t i = 0; i < count; ++i)
    {
        if (!text.empty())
        {
            text += ' ';
        }
        text += std::to_string(readout.sensorIds[i]);
        text += ':';
        text += std::to_string(readout.sensorPeriodsMs[i]);
    }
    return text;
}

struct ReadoutPublisher::State
{
    State(sdbusplus::bus_t& bus, IdentityResolver resolver) :
        bus(bus), resolver(std::move(resolver)),
        manager(bus, std::string(kReadoutRoot).c_str())
    {}

    sdbusplus::bus_t& bus;
    IdentityResolver resolver;
    /** InterfacesAdded/Removed for everything below kReadoutRoot: the
     *  mapper learns of objects created after pldmd acquired its name. */
    sdbusplus::server::manager_t manager;
    std::map<std::string, ReadoutObject, std::less<>> objects;
    std::set<std::string, std::less<>> refused;

    ReadoutChange apply(const tal::nst::DeviceReadout& readout, bool removed);
    ReadoutChange create(const tal::nst::DeviceReadout& readout,
                         const std::string& path);
    static ReadoutChange update(ReadoutObject& entry,
                                const tal::nst::DeviceReadout& readout,
                                sdbusplus::bus_t& bus);
};

ReadoutChange ReadoutPublisher::State::apply(
    const tal::nst::DeviceReadout& readout, bool removed)
{
    ReadoutChange change;
    const auto it = objects.find(readout.identity);

    if (removed)
    {
        if (it == objects.end())
        {
            return change; // never published: nothing to drop
        }
        lg2::info("NST read-out: {PATH} removed (device {ID} withdrawn)",
                  "PATH", it->second.path, "ID", readout.identity);
        objects.erase(it); // ~object_t emits InterfacesRemoved
        change.kind = ReadoutChange::Kind::Removed;
        return change;
    }

    const std::string path = readoutObjectPath(readout.deviceUuidv8);
    if (path.empty())
    {
        lg2::warning("NST read-out: device {ID} reported without a URN", "ID",
                     readout.identity);
        return change;
    }

    if (it != objects.end())
    {
        if (it->second.path == path)
        {
            return update(it->second, readout, bus);
        }
        // The URN of a known identity changed (not expected: the module
        // derives it from the identity): republish at the new path.
        lg2::warning("NST read-out: URN of {ID} changed, {OLD} -> {NEW}", "ID",
                     readout.identity, "OLD", it->second.path, "NEW", path);
        objects.erase(it);
    }
    else
    {
        // Only a device pldmd itself produces gets an object here. A
        // read-out for an identity no terminus carries is logged once.
        const auto name = resolver ? resolver(readout.identity)
                                   : std::optional<std::string>{};
        if (!name)
        {
            if (refused.insert(readout.identity).second)
            {
                lg2::warning(
                    "NST read-out: identity {ID} matches no terminus; not published",
                    "ID", readout.identity);
            }
            return change;
        }
        lg2::info("NST read-out: {PATH} for terminus {NAME} (device {ID})",
                  "PATH", path, "NAME", *name, "ID", readout.identity);
    }
    return create(readout, path);
}

ReadoutChange ReadoutPublisher::State::create(
    const tal::nst::DeviceReadout& readout, const std::string& path)
{
    // Every property is set before the object is announced: the one
    // InterfacesAdded carries the complete read-out, no PropertiesChanged.
    // The read-out's serialNumber and catalogueRevision are not published:
    // the Device interface carries SchemaId, DeviceUUIDv8, DeviceId,
    // SensorIds, SensorPeriods and Knobs only; the serial reaches the wire
    // through describeDevice. The read-out identity (the CPU position text)
    // keys the object here and has no property; DeviceId is the read-out's
    // deviceId (DeviceDetail.id as sent).
    auto object = std::make_unique<ReadoutIntf>(
        bus, path.c_str(), ReadoutIntf::action::defer_emit);
    object->DeviceIntf::schemaId(readout.schemaId, true);
    object->DeviceIntf::deviceUUIDv8(readout.deviceUuidv8, true);
    object->DeviceIntf::deviceId(readout.deviceId, true);
    object->DeviceIntf::sensorIds(readout.sensorIds, true);
    object->DeviceIntf::sensorPeriods(periodTuples(readout), true);
    object->DeviceIntf::knobs(knobTuples(readout.knobs), true);
    object->emit_object_added();

    objects.insert_or_assign(
        readout.identity,
        ReadoutObject{readout.identity, path, std::move(object),
                      readout.sensorPeriodsMs});
    if (!readout.sensorPeriodsMs.empty())
    {
        // A device that registers before its first sensor has no period
        // to name yet; the update that brings the sensors logs them.
        lg2::info("NST read-out: device {ID} sensor periods (id:ms) {PERIODS}",
                  "ID", readout.identity, "PERIODS",
                  sensorPeriodsText(readout));
    }
    ReadoutChange change;
    change.kind = ReadoutChange::Kind::Created;
    return change;
}

ReadoutChange ReadoutPublisher::State::update(
    ReadoutObject& entry, const tal::nst::DeviceReadout& readout,
    sdbusplus::bus_t& bus)
{
    // Each setter skips its own signal; what changed goes out in one
    // PropertiesChanged at the end: one signal per callback.
    ChangedProperties changed;
    if (entry.sensorPeriodsMs != readout.sensorPeriodsMs)
    {
        // SensorPeriods below carries the periods; the journal names them
        // too, once per change (a sensor registered, or its polling list
        // was rebuilt), so they can be read without a Redfish layer.
        entry.sensorPeriodsMs = readout.sensorPeriodsMs;
        lg2::info("NST read-out: device {ID} sensor periods (id:ms) {PERIODS}",
                  "ID", readout.identity, "PERIODS",
                  sensorPeriodsText(readout));
    }
    auto& object = *entry.object;
    auto set = [&object,
                &changed](const char* name, auto value, auto get, auto setter) {
        if ((object.*get)() != value)
        {
            (object.*setter)(value, true);
            changed.emplace(name, std::move(value));
        }
    };

    using Dev = DeviceIntf;
    set("SchemaId", readout.schemaId,
        static_cast<uint32_t (Dev::*)() const>(&Dev::schemaId),
        static_cast<uint32_t (Dev::*)(uint32_t, bool)>(&Dev::schemaId));
    set("DeviceUUIDv8", readout.deviceUuidv8,
        static_cast<std::string (Dev::*)() const>(&Dev::deviceUUIDv8),
        static_cast<std::string (Dev::*)(std::string, bool)>(
            &Dev::deviceUUIDv8));
    set("DeviceId", readout.deviceId,
        static_cast<std::string (Dev::*)() const>(&Dev::deviceId),
        static_cast<std::string (Dev::*)(std::string, bool)>(&Dev::deviceId));
    set("SensorIds", readout.sensorIds,
        static_cast<std::vector<int32_t> (Dev::*)() const>(&Dev::sensorIds),
        static_cast<std::vector<int32_t> (Dev::*)(std::vector<int32_t>, bool)>(
            &Dev::sensorIds));
    set("SensorPeriods", periodTuples(readout),
        static_cast<std::vector<PeriodTuple> (Dev::*)() const>(
            &Dev::sensorPeriods),
        static_cast<std::vector<PeriodTuple> (
            Dev::*)(std::vector<PeriodTuple>, bool)>(&Dev::sensorPeriods));
    set("Knobs", knobTuples(readout.knobs),
        static_cast<std::vector<KnobTuple> (Dev::*)() const>(&Dev::knobs),
        static_cast<std::vector<KnobTuple> (
            Dev::*)(std::vector<KnobTuple>, bool)>(&Dev::knobs));

    ReadoutChange change;
    for (const auto& [name, value] : changed)
    {
        change.changed.push_back(name);
    }
    if (changed.empty())
    {
        change.kind = ReadoutChange::Kind::Unchanged;
        return change;
    }
    emitPropertiesChanged(bus, entry.path, Dev::interface, changed);
    change.kind = ReadoutChange::Kind::Updated;
    return change;
}

ReadoutPublisher::ReadoutPublisher(sdbusplus::bus_t& bus,
                                   IdentityResolver resolver) :
    state(std::make_shared<State>(bus, std::move(resolver)))
{}

ReadoutPublisher::~ReadoutPublisher() = default;

void ReadoutPublisher::subscribe()
{
    // Weak: the module keeps the callback for the life of the process and
    // may post one more change while pldmd tears down; it then finds no
    // publisher and does nothing. The callback runs on pldmd's loop through
    // loopPost() and never under a module lock (tal.hpp).
    std::weak_ptr<State> weak = state;
    tal::TelemetryAggregator::onNstDeviceChanged(
        [weak](const tal::nst::DeviceReadout& readout, bool removed) {
            if (auto locked = weak.lock())
            {
                try
                {
                    locked->apply(readout, removed);
                }
                catch (const std::exception& e)
                {
                    lg2::error("NST read-out: publishing {ID} failed: {E}",
                               "ID", readout.identity, "E", e.what());
                }
            }
        },
        loopPost());
}

ReadoutChange ReadoutPublisher::apply(const tal::nst::DeviceReadout& readout,
                                      bool removed) noexcept
{
    try
    {
        return state->apply(readout, removed);
    }
    catch (const std::exception& e)
    {
        lg2::error("NST read-out: publishing {ID} failed: {E}", "ID",
                   readout.identity, "E", e.what());
        return {};
    }
}

const ReadoutObject* ReadoutPublisher::find(std::string_view identity) const
{
    const auto it = state->objects.find(identity);
    return it == state->objects.end() ? nullptr : &it->second;
}

size_t ReadoutPublisher::size() const
{
    return state->objects.size();
}

size_t ReadoutPublisher::skippedIdentities() const
{
    return state->refused.size();
}

} // namespace pldm::platform_mc::nst
