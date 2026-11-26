/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION &
 * AFFILIATES. All rights reserved. SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <com/nvidia/Telemetry/Nst/Participant/server.hpp>
#include <sdbusplus/bus.hpp>
#include <sdbusplus/server/object.hpp>
#include <tal.hpp>

#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

/**
 * The NST participant object of pldmd (five properties, three states).
 *
 * Every NST participant on a Manager (the gateway daemon on a BMC, each
 * producer daemon on an HMC) publishes one object with
 * com.nvidia.Telemetry.Nst.Participant on its own service: Name and Role
 * (constant), State (Stopped, Running, Failed), Reason and Connected, all
 * read-only. bmcweb finds every participant through the object mapper by
 * that interface alone, any service, any path, and composes a Status view;
 * it knows no participant's service name or path. The settings object
 * stays the only configuration contract: a participant acts on the stored
 * settings when they change, there is no trigger on this interface.
 *
 * pldmd publishes the object as soon as the platform manager exists,
 * before the TAL namespace init creates the module (Stopped, Reason
 * LibraryNotReady), so a participant is never invisible to the mapper;
 * State, Reason and Connected then follow the nvidia-tal NST module's
 * participant read-out at /xyz/openbmc_project/telemetry/nst/participant,
 * under the ObjectManager the device read-out serves at
 * /xyz/openbmc_project/telemetry/nst, Role Producer. Nothing here blocks
 * pldmd's loop.
 */
namespace pldm::platform_mc::nst
{

inline constexpr std::string_view kParticipantPath =
    "/xyz/openbmc_project/telemetry/nst/participant";

using ParticipantIntf = sdbusplus::server::object_t<
    sdbusplus::server::com::nvidia::telemetry::nst::Participant>;
using ParticipantState =
    sdbusplus::server::com::nvidia::telemetry::nst::Participant::State;
using ParticipantReason =
    sdbusplus::server::com::nvidia::telemetry::nst::Participant::Reason;

/** The Name this service publishes: the daemon, for lists. */
inline constexpr std::string_view kParticipantName = "pldmd";

/** The PDI enums for a module state and reason. */
ParticipantState toDbusState(tal::nst::ParticipantState state);
ParticipantReason toDbusReason(tal::nst::ParticipantReason reason);

/** The value types of the mutable Participant properties on the wire. */
using PropertyValue = std::variant<std::string, bool>;
/** The changed_properties map of one PropertiesChanged signal: name to
 *  value, enumerations as their full dotted strings. */
using ChangedProperties = std::map<std::string, PropertyValue>;

/** What one apply() did; the test pins the coalescing rule with it. */
struct ParticipantChange
{
    /** the property names in the one PropertiesChanged signal, in
     *  interface order (State, Reason, Connected); empty when nothing
     *  changed (no signal) */
    std::vector<std::string> changed;
    /** the signal's payload: exactly the changed properties with the
     *  values sent (the same names as `changed`) */
    ChangedProperties values;
};

/** The object: the generated interface with Name and Role set once at
 *  construction (const properties, never signalled) and the three mutable
 *  properties at their daemon-start values. */
class ParticipantObject : public ParticipantIntf
{
  public:
    ParticipantObject(sdbusplus::bus_t& bus, const char* path);
};

class ParticipantPublisher
{
  public:
    explicit ParticipantPublisher(sdbusplus::bus_t& bus);
    ~ParticipantPublisher();
    ParticipantPublisher(const ParticipantPublisher&) = delete;
    ParticipantPublisher& operator=(const ParticipantPublisher&) = delete;

    /** Subscribe to the module's participant changes, delivered on pldmd's
     *  loop through nst::loopPost(). The current read-out is replayed.
     *  Throws when the loop poster cannot be created (its first use
     *  creates it); nothing is subscribed then. */
    void subscribe();

    /** The callback body. Public for the unit test. Loop thread only. */
    ParticipantChange apply(
        const tal::nst::ParticipantReadout& readout) noexcept;

    const ParticipantObject& object() const;

  private:
    struct State;
    std::shared_ptr<State> state;
};

} // namespace pldm::platform_mc::nst
