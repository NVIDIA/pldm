/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION &
 * AFFILIATES. All rights reserved. SPDX-License-Identifier: Apache-2.0
 */
#include "nst_participant.hpp"

#include "nst_rule.hpp" // loopPost()

#include <phosphor-logging/lg2.hpp>
#include <sdbusplus/message.hpp>

#include <map>
#include <utility>
#include <variant>

PHOSPHOR_LOG2_USING;

namespace pldm::platform_mc::nst
{

namespace
{

using Intf = sdbusplus::server::com::nvidia::telemetry::nst::Participant;

void emitPropertiesChanged(sdbusplus::bus_t& bus, const std::string& path,
                           const ChangedProperties& changed)
{
    if (changed.empty())
    {
        return;
    }
    auto signal = bus.new_signal(
        path.c_str(), "org.freedesktop.DBus.Properties", "PropertiesChanged");
    signal.append(std::string(Intf::interface), changed,
                  std::vector<std::string>{});
    signal.signal_send();
}

} // namespace

ParticipantState toDbusState(tal::nst::ParticipantState state)
{
    using M = tal::nst::ParticipantState;
    switch (state)
    {
        case M::Stopped:
            return ParticipantState::Stopped;
        case M::Running:
            return ParticipantState::Running;
        case M::Failed:
            return ParticipantState::Failed;
    }
    return ParticipantState::Failed;
}

ParticipantReason toDbusReason(tal::nst::ParticipantReason reason)
{
    using M = tal::nst::ParticipantReason;
    switch (reason)
    {
        case M::None:
            return ParticipantReason::None;
        case M::Disabled:
            return ParticipantReason::Disabled;
        case M::SettingsNotRead:
            return ParticipantReason::SettingsNotRead;
        case M::LibraryNotReady:
            return ParticipantReason::LibraryNotReady;
        case M::InvalidConfiguration:
            return ParticipantReason::InvalidConfiguration;
        case M::TransportNotAllowed:
            return ParticipantReason::TransportNotAllowed;
        case M::IngressUnavailable:
            // A gateway reason; a producer never reports it, mapped so the
            // enumeration stays exhaustive.
            return ParticipantReason::IngressUnavailable;
        case M::LibraryLost:
            return ParticipantReason::LibraryLost;
    }
    return ParticipantReason::InvalidConfiguration;
}

ParticipantObject::ParticipantObject(sdbusplus::bus_t& bus, const char* path) :
    ParticipantIntf(bus, path, ParticipantIntf::action::defer_emit)
{
    // Published from daemon start, before the module exists: Stopped with
    // the reason; every property set before the one InterfacesAdded. Name
    // and Role are const properties, set here once and never again.
    name(std::string(kParticipantName), true);
    role(Intf::Role::Producer, true);
    state(ParticipantState::Stopped, true);
    reason(ParticipantReason::LibraryNotReady, true);
    connected(false, true);
    emit_object_added();
}

struct ParticipantPublisher::State
{
    explicit State(sdbusplus::bus_t& bus) :
        bus(bus), object(bus, std::string(kParticipantPath).c_str())
    {}
    sdbusplus::bus_t& bus;
    // Under the ObjectManager of the device read-out (nst_readout.cpp,
    // kReadoutRoot): no second manager here.
    ParticipantObject object;

    ParticipantChange apply(const tal::nst::ParticipantReadout& r)
    {
        ChangedProperties changed;
        ParticipantChange change;
        const auto st = toDbusState(r.state);
        if (object.state() != st)
        {
            object.state(st, true);
            change.changed.emplace_back("State");
            changed.emplace("State", Intf::convertStateToString(st));
        }
        const auto why = toDbusReason(r.reason);
        if (object.reason() != why)
        {
            object.reason(why, true);
            change.changed.emplace_back("Reason");
            changed.emplace("Reason", Intf::convertReasonToString(why));
        }
        if (object.connected() != r.connected)
        {
            object.connected(r.connected, true);
            change.changed.emplace_back("Connected");
            changed.emplace("Connected", r.connected);
        }
        if (!changed.empty())
        {
            info("NST participant: {STATE} {REASON} connected {CONN}", "STATE",
                 Intf::convertStateToString(st), "REASON",
                 Intf::convertReasonToString(why), "CONN", r.connected);
            emitPropertiesChanged(bus, std::string(kParticipantPath), changed);
        }
        change.values = std::move(changed);
        return change;
    }
};

ParticipantPublisher::ParticipantPublisher(sdbusplus::bus_t& bus) :
    state(std::make_shared<State>(bus))
{}

ParticipantPublisher::~ParticipantPublisher() = default;

void ParticipantPublisher::subscribe()
{
    // Weak, as the device read-out: a change posted while pldmd tears down
    // finds no publisher. Runs on pldmd's loop through loopPost(), never
    // under a module lock.
    std::weak_ptr<State> weak = state;
    tal::TelemetryAggregator::onNstParticipantChanged(
        [weak](const tal::nst::ParticipantReadout& readout) {
            if (auto locked = weak.lock())
            {
                try
                {
                    locked->apply(readout);
                }
                catch (const std::exception& e)
                {
                    error("NST participant: publishing failed: {E}", "E",
                          e.what());
                }
            }
        },
        loopPost());
}

ParticipantChange ParticipantPublisher::apply(
    const tal::nst::ParticipantReadout& readout) noexcept
{
    try
    {
        return state->apply(readout);
    }
    catch (const std::exception& e)
    {
        error("NST participant: publishing failed: {E}", "E", e.what());
        return {};
    }
}

const ParticipantObject& ParticipantPublisher::object() const
{
    return state->object;
}

} // namespace pldm::platform_mc::nst
