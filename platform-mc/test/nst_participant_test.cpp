/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION &
 * AFFILIATES. All rights reserved. SPDX-License-Identifier: Apache-2.0
 */

/**
 * NST participant publisher: read-outs as the nvidia-tal module would
 * deliver them are fed into ParticipantPublisher::apply on a default bus;
 * the derivation is the module's (tested in nvidia-tal).
 */
#include "platform-mc/nst_participant.hpp"

#include <sdbusplus/bus.hpp>
#include <sdbusplus/test/sdbus_mock.hpp>

#include <cerrno>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

using namespace pldm::platform_mc::nst;
using ::testing::_;
using ::testing::NiceMock;
using ::testing::Return;

namespace
{

tal::nst::ParticipantReadout running()
{
    tal::nst::ParticipantReadout r;
    r.state = tal::nst::ParticipantState::Running;
    r.reason = tal::nst::ParticipantReason::None;
    r.connected = true;
    return r;
}

struct NstParticipantTest : testing::Test
{
    NstParticipantTest() : bus(sdbusplus::bus::new_default()), publisher(bus) {}
    sdbusplus::bus_t bus;
    ParticipantPublisher publisher;
};

} // namespace

TEST(NstParticipantState, EveryModuleStateHasItsDbusValue)
{
    using M = tal::nst::ParticipantState;
    EXPECT_EQ(toDbusState(M::Stopped), ParticipantState::Stopped);
    EXPECT_EQ(toDbusState(M::Running), ParticipantState::Running);
    EXPECT_EQ(toDbusState(M::Failed), ParticipantState::Failed);
}

TEST(NstParticipantState, EveryModuleReasonHasItsDbusValue)
{
    using M = tal::nst::ParticipantReason;
    EXPECT_EQ(toDbusReason(M::None), ParticipantReason::None);
    EXPECT_EQ(toDbusReason(M::Disabled), ParticipantReason::Disabled);
    EXPECT_EQ(toDbusReason(M::SettingsNotRead),
              ParticipantReason::SettingsNotRead);
    EXPECT_EQ(toDbusReason(M::LibraryNotReady),
              ParticipantReason::LibraryNotReady);
    EXPECT_EQ(toDbusReason(M::InvalidConfiguration),
              ParticipantReason::InvalidConfiguration);
    EXPECT_EQ(toDbusReason(M::TransportNotAllowed),
              ParticipantReason::TransportNotAllowed);
    // gateway-only reason; a producer never reports it, mapped all the same
    EXPECT_EQ(toDbusReason(M::IngressUnavailable),
              ParticipantReason::IngressUnavailable);
    EXPECT_EQ(toDbusReason(M::LibraryLost), ParticipantReason::LibraryLost);
}

TEST_F(NstParticipantTest, ObjectIsAProducerStoppedUntilTheModuleExists)
{
    using Intf = sdbusplus::server::com::nvidia::telemetry::nst::Participant;
    const auto& o = publisher.object();
    EXPECT_EQ(o.name(), "pldmd");
    EXPECT_EQ(o.role(), Intf::Role::Producer);
    // From daemon start, before the module exists: Stopped with the reason.
    EXPECT_EQ(o.state(), ParticipantState::Stopped);
    EXPECT_EQ(o.reason(), ParticipantReason::LibraryNotReady);
    EXPECT_FALSE(o.connected());
}

TEST_F(NstParticipantTest, ChangedPropertiesAreOneSignalNamingThem)
{
    const auto change = publisher.apply(running());
    EXPECT_EQ(change.changed,
              (std::vector<std::string>{"State", "Reason", "Connected"}));
    const auto& o = publisher.object();
    EXPECT_EQ(o.state(), ParticipantState::Running);
    EXPECT_EQ(o.reason(), ParticipantReason::None);
    EXPECT_TRUE(o.connected());
    // Name and Role are const: still what the constructor set
    EXPECT_EQ(o.name(), "pldmd");
    // the same read-out again moves nothing
    EXPECT_TRUE(publisher.apply(running()).changed.empty());
}

TEST_F(NstParticipantTest, FailedCarriesTheSettingsProblem)
{
    publisher.apply(running());
    auto r = running();
    r.state = tal::nst::ParticipantState::Failed;
    r.reason = tal::nst::ParticipantReason::TransportNotAllowed;
    r.connected = false;
    const auto change = publisher.apply(r);
    EXPECT_EQ(change.changed,
              (std::vector<std::string>{"State", "Reason", "Connected"}));
    EXPECT_EQ(publisher.object().state(), ParticipantState::Failed);
    EXPECT_EQ(publisher.object().reason(),
              ParticipantReason::TransportNotAllowed);
    EXPECT_FALSE(publisher.object().connected());
}

TEST_F(NstParticipantTest, RetryingIsStillRunningWithConnectedFalse)
{
    // No Degraded state; a module retrying by itself stays Running with
    // Reason None, and only Connected moves.
    publisher.apply(running());
    auto r = running();
    r.connected = false;
    const auto change = publisher.apply(r);
    EXPECT_EQ(change.changed, (std::vector<std::string>{"Connected"}));
    EXPECT_EQ(publisher.object().state(), ParticipantState::Running);
    EXPECT_EQ(publisher.object().reason(), ParticipantReason::None);
    EXPECT_FALSE(publisher.object().connected());
}

TEST_F(NstParticipantTest, SignalPayloadIsTheChangedPropertiesWithDottedEnums)
{
    // What goes on the wire: exactly the changed properties, the
    // enumerations as the interface's full dotted strings (what a Redfish
    // reader unpacks), Connected as a bool; never Name or Role.
    const auto first = publisher.apply(running());
    ASSERT_EQ(first.values.size(), 3u);
    EXPECT_EQ(std::get<std::string>(first.values.at("State")),
              "com.nvidia.Telemetry.Nst.Participant.State.Running");
    EXPECT_EQ(std::get<std::string>(first.values.at("Reason")),
              "com.nvidia.Telemetry.Nst.Participant.Reason.None");
    EXPECT_EQ(std::get<bool>(first.values.at("Connected")), true);
    EXPECT_FALSE(first.values.contains("Name"));
    EXPECT_FALSE(first.values.contains("Role"));
    for (const auto& name : first.changed)
    {
        EXPECT_TRUE(first.values.contains(name)) << name;
    }

    // a partial change carries only what moved
    auto r = running();
    r.state = tal::nst::ParticipantState::Failed;
    r.reason = tal::nst::ParticipantReason::LibraryLost;
    const auto second = publisher.apply(r);
    ASSERT_EQ(second.values.size(), 2u);
    EXPECT_FALSE(second.values.contains("Connected"));
    EXPECT_EQ(std::get<std::string>(second.values.at("State")),
              "com.nvidia.Telemetry.Nst.Participant.State.Failed");
    EXPECT_EQ(std::get<std::string>(second.values.at("Reason")),
              "com.nvidia.Telemetry.Nst.Participant.Reason.LibraryLost");

    // the same read-out again: no payload at all
    EXPECT_TRUE(publisher.apply(r).values.empty());
}

TEST_F(NstParticipantTest, EachModuleValueMapsToItsOwnDbusValueOnTheWire)
{
    // The exhaustive mapping as the signal carries it: every module state
    // and reason reaches the wire as its own dotted string. Consecutive
    // rows differ, so each apply() moves the property under test.
    using S = tal::nst::ParticipantState;
    using R = tal::nst::ParticipantReason;
    const std::vector<std::pair<S, std::string>> states = {
        {S::Running, "Running"},
        {S::Failed, "Failed"},
        {S::Stopped, "Stopped"}};
    for (const auto& [state, text] : states)
    {
        auto r = running();
        r.state = state;
        const auto change = publisher.apply(r);
        EXPECT_EQ(std::get<std::string>(change.values.at("State")),
                  "com.nvidia.Telemetry.Nst.Participant.State." + text);
    }
    const std::vector<std::pair<R, std::string>> reasons = {
        {R::Disabled, "Disabled"},
        {R::SettingsNotRead, "SettingsNotRead"},
        {R::LibraryNotReady, "LibraryNotReady"},
        {R::InvalidConfiguration, "InvalidConfiguration"},
        {R::TransportNotAllowed, "TransportNotAllowed"},
        {R::IngressUnavailable, "IngressUnavailable"},
        {R::LibraryLost, "LibraryLost"},
        {R::None, "None"}};
    for (const auto& [reason, text] : reasons)
    {
        auto r = running();
        r.state = S::Stopped;
        r.reason = reason;
        const auto change = publisher.apply(r);
        EXPECT_EQ(std::get<std::string>(change.values.at("Reason")),
                  "com.nvidia.Telemetry.Nst.Participant.Reason." + text);
    }
}

TEST(NstParticipantFailure, AFailingSignalDoesNotPropagateOutOfApply)
{
    // On a mocked bus that refuses the signal (sdbusplus throws): apply()
    // reports no change and nothing escapes to the loop.
    NiceMock<sdbusplus::SdBusMock> mock;
    sdbusplus::bus_t bus = sdbusplus::get_mocked_new(&mock);
    ParticipantPublisher publisher{bus};
    EXPECT_CALL(mock, sd_bus_message_new_signal(_, _, _, _, _))
        .WillOnce(Return(-ENOMEM));
    ParticipantChange change;
    EXPECT_NO_THROW(change = publisher.apply(running()));
    EXPECT_TRUE(change.changed.empty());
    EXPECT_TRUE(change.values.empty());
}

TEST(NstParticipantState, AValueOutsideTheModuleEnumerationMapsToAFailure)
{
    // A newer module may report a value this build does not know: the
    // object then shows the failure states rather than a guess.
    const auto state = static_cast<tal::nst::ParticipantState>(0x7F);
    const auto reason = static_cast<tal::nst::ParticipantReason>(0x7F);
    EXPECT_EQ(toDbusState(state), ParticipantState::Failed);
    EXPECT_EQ(toDbusReason(reason), ParticipantReason::InvalidConfiguration);
}

TEST_F(NstParticipantTest, SubscribingWithoutAModuleLeavesTheObjectAlone)
{
    // No NST module exists in the unit test process: the library keeps no
    // subscription and calls nothing back.
    EXPECT_NO_THROW(publisher.subscribe());
    EXPECT_EQ(publisher.object().state(), ParticipantState::Stopped);
    EXPECT_EQ(publisher.object().reason(), ParticipantReason::LibraryNotReady);
}
