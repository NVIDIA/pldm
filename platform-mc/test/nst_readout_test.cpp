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

/**
 * The NST read-out publisher (platform-mc/nst_readout.hpp) against a fake
 * tal::nst::DeviceReadout: the object path rule, the object and its
 * properties on the first callback, the coalesced update, the removal, and
 * the refusal of an identity no terminus carries. The module is not
 * involved: the test hands the read-out to apply() as the module's callback
 * would, on this thread.
 */
#include "platform-mc/nst_readout.hpp"

#include <sdbusplus/bus.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <gtest/gtest.h>

using namespace pldm::platform_mc::nst;

using Periods = std::vector<std::tuple<int32_t, uint32_t>>;

namespace
{

constexpr auto kIdentity = "CPU_0"; // the position text (19 Nov 2026)
constexpr auto kOtherIdentity = "CPU_1";
constexpr auto kUrn = "00001648-0000-8000-8000-0123456789ab";
constexpr auto kPath =
    "/xyz/openbmc_project/telemetry/nst/devices/00001648_0000_8000_8000_0123456789ab";

tal::nst::DeviceReadout cpuReadout()
{
    tal::nst::DeviceReadout r;
    r.identity = kIdentity;
    r.schemaId = 0x1648;
    r.deviceUuidv8 = kUrn;
    r.deviceId = "0100000081C1187800000014C0810508";
    r.serialNumber = "0100000081C1187800000014C0810508";
    r.catalogueRevision = "r12"; // carried by the read-out, not published
    r.sensorIds = {1, 2, 3};
    r.sensorPeriodsMs = {249, 249, 30000};
    r.knobs = {{"CPUPower", 0xFFFFFFFFu}};
    return r;
}

struct NstReadoutTest : testing::Test
{
    NstReadoutTest() :
        bus(sdbusplus::bus::new_default()),
        publisher(bus, [](std::string_view identity) {
            return identity == kIdentity
                       ? std::optional<std::string>("ProcessorModule_0")
                       : std::nullopt;
        })
    {}

    sdbusplus::bus_t bus;
    ReadoutPublisher publisher;
};

} // namespace

TEST(NstReadoutPath, DevicesPathFromTheUrnWithUnderscores)
{
    EXPECT_EQ(kPath, readoutObjectPath(kUrn));
    EXPECT_EQ("/xyz/openbmc_project/telemetry/nst/devices/a_b_c",
              readoutObjectPath("a-b.c"));
    EXPECT_TRUE(readoutObjectPath("").empty());
}

TEST_F(NstReadoutTest, FirstCallbackCreatesTheObjectWithEveryProperty)
{
    const auto change = publisher.apply(cpuReadout(), false);
    EXPECT_EQ(ReadoutChange::Kind::Created, change.kind);
    EXPECT_TRUE(change.changed.empty());
    ASSERT_EQ(1u, publisher.size());

    const auto* entry = publisher.find(kIdentity);
    ASSERT_NE(nullptr, entry);
    EXPECT_EQ(kIdentity, entry->identity);
    EXPECT_EQ(kPath, entry->path);
    ASSERT_NE(nullptr, entry->object);
    const auto& object = *entry->object;
    EXPECT_EQ(0x1648u, object.schemaId());
    EXPECT_EQ(kUrn, object.deviceUUIDv8());
    EXPECT_EQ("0100000081C1187800000014C0810508", object.deviceId());
    EXPECT_EQ((std::vector<int32_t>{1, 2, 3}), object.sensorIds());
    // each sensor id beside the period pldmd stated for it
    const Periods periods{{1, 249}, {2, 249}, {3, 30000}};
    EXPECT_EQ(periods, object.sensorPeriods());
    const std::vector<std::tuple<std::string, uint32_t>> knobs{
        {"CPUPower", 0xFFFFFFFFu}};
    EXPECT_EQ(knobs, object.knobs());
}

TEST_F(NstReadoutTest, UpdateKeepsTheObjectAndNamesTheChangedProperties)
{
    ASSERT_EQ(ReadoutChange::Kind::Created,
              publisher.apply(cpuReadout(), false).kind);
    const auto* before = publisher.find(kIdentity)->object.get();

    auto readout = cpuReadout();
    readout.serialNumber = "ABCDEF0123456789ABCDEF0123456789";
    readout.deviceId = readout.serialNumber;
    readout.sensorIds = {1, 2, 3, 4};
    readout.sensorPeriodsMs = {249, 249, 30000, 30000};
    const auto change = publisher.apply(readout, false);
    EXPECT_EQ(ReadoutChange::Kind::Updated, change.kind);
    EXPECT_EQ(
        (std::vector<std::string>{"DeviceId", "SensorIds", "SensorPeriods"}),
        change.changed)
        << "one signal names all three (the periods follow the ids); the "
           "read-out's serialNumber is not a Device property";

    ASSERT_EQ(1u, publisher.size());
    const auto* entry = publisher.find(kIdentity);
    ASSERT_NE(nullptr, entry);
    EXPECT_EQ(before, entry->object.get()) << "the object was recreated";
    EXPECT_EQ(kPath, entry->path);
    EXPECT_EQ("ABCDEF0123456789ABCDEF0123456789", entry->object->deviceId());
    EXPECT_EQ((std::vector<int32_t>{1, 2, 3, 4}), entry->object->sensorIds());
    const Periods periods{{1, 249}, {2, 249}, {3, 30000}, {4, 30000}};
    EXPECT_EQ(periods, entry->object->sensorPeriods());
    EXPECT_EQ(kUrn, entry->object->deviceUUIDv8());

    const auto same = publisher.apply(readout, false);
    EXPECT_EQ(ReadoutChange::Kind::Unchanged, same.kind);
    EXPECT_TRUE(same.changed.empty());
}

TEST(NstReadoutPeriods, TextPairsEachSensorIdWithItsPeriod)
{
    EXPECT_EQ("1:249 2:249 3:30000", sensorPeriodsText(cpuReadout()));
    // a producer that states none: zeros, still one entry per sensor
    auto none = cpuReadout();
    none.sensorPeriodsMs = {0, 0, 0};
    EXPECT_EQ("1:0 2:0 3:0", sensorPeriodsText(none));
    // lists of different lengths (not expected): the common part only
    auto shorter = cpuReadout();
    shorter.sensorPeriodsMs = {249};
    EXPECT_EQ("1:249", sensorPeriodsText(shorter));
    EXPECT_EQ("", sensorPeriodsText(tal::nst::DeviceReadout{}));
}

TEST_F(NstReadoutTest, APeriodChangeAloneNamesSensorPeriodsOnly)
{
    ASSERT_EQ(ReadoutChange::Kind::Created,
              publisher.apply(cpuReadout(), false).kind);
    // sensor 3 is now read on every cycle: SensorPeriods moves, SensorIds
    // and the object stay as they are
    auto readout = cpuReadout();
    readout.sensorPeriodsMs = {249, 249, 249};
    const auto change = publisher.apply(readout, false);
    EXPECT_EQ(ReadoutChange::Kind::Updated, change.kind);
    EXPECT_EQ((std::vector<std::string>{"SensorPeriods"}), change.changed);
    EXPECT_EQ(1u, publisher.size());

    const auto& object = *publisher.find(kIdentity)->object;
    const Periods periods{{1, 249}, {2, 249}, {3, 249}};
    EXPECT_EQ(periods, object.sensorPeriods());
    EXPECT_EQ((std::vector<int32_t>{1, 2, 3}), object.sensorIds());
}

TEST_F(NstReadoutTest, ASensorWithNoStatedPeriodIsPublishedWithZero)
{
    // a period list shorter than the id list (not expected from the
    // module): every id still has an entry, 0 for the ones not stated
    auto readout = cpuReadout();
    readout.sensorPeriodsMs = {249};
    ASSERT_EQ(ReadoutChange::Kind::Created,
              publisher.apply(readout, false).kind);
    const auto& object = *publisher.find(kIdentity)->object;
    const Periods periods{{1, 249}, {2, 0}, {3, 0}};
    EXPECT_EQ(periods, object.sensorPeriods());
}

TEST_F(NstReadoutTest, RemovedDropsTheObject)
{
    ASSERT_EQ(ReadoutChange::Kind::Created,
              publisher.apply(cpuReadout(), false).kind);
    EXPECT_EQ(ReadoutChange::Kind::Removed,
              publisher.apply(cpuReadout(), true).kind);
    EXPECT_EQ(0u, publisher.size());
    EXPECT_EQ(nullptr, publisher.find(kIdentity));

    // A second withdrawal, or one for a device never published, is nothing.
    EXPECT_EQ(ReadoutChange::Kind::Skipped,
              publisher.apply(cpuReadout(), true).kind);
    EXPECT_EQ(0u, publisher.size());

    // The device may come back (terminus re-added): published again.
    EXPECT_EQ(ReadoutChange::Kind::Created,
              publisher.apply(cpuReadout(), false).kind);
    EXPECT_EQ(1u, publisher.size());
}

TEST_F(NstReadoutTest, IdentityOfNoTerminusIsRefusedOnce)
{
    auto readout = cpuReadout();
    readout.identity = kOtherIdentity;
    EXPECT_EQ(ReadoutChange::Kind::Skipped,
              publisher.apply(readout, false).kind);
    EXPECT_EQ(ReadoutChange::Kind::Skipped,
              publisher.apply(readout, false).kind);
    EXPECT_EQ(0u, publisher.size());
    EXPECT_EQ(nullptr, publisher.find(kOtherIdentity));
    EXPECT_EQ(1u, publisher.skippedIdentities()) << "logged once per identity";
    EXPECT_EQ(ReadoutChange::Kind::Skipped,
              publisher.apply(readout, true).kind);
}

TEST_F(NstReadoutTest, DeviceWithoutUrnIsSkipped)
{
    auto readout = cpuReadout();
    readout.deviceUuidv8.clear();
    EXPECT_EQ(ReadoutChange::Kind::Skipped,
              publisher.apply(readout, false).kind);
    EXPECT_EQ(0u, publisher.size());
    EXPECT_EQ(0u, publisher.skippedIdentities()) << "the identity is known";
}

TEST_F(NstReadoutTest, EveryReadoutPropertyIsNamedWhenItChanges)
{
    ASSERT_EQ(ReadoutChange::Kind::Created,
              publisher.apply(cpuReadout(), false).kind);

    // The URN text differs but maps to the same object path, so the object
    // is updated in place and all six properties move in one signal.
    auto readout = cpuReadout();
    readout.schemaId = 0x1649;
    readout.deviceUuidv8 = "00001648.0000.8000.8000.0123456789ab";
    readout.deviceId = "FFFFFFFF";
    readout.sensorIds = {7};
    readout.sensorPeriodsMs = {999};
    readout.knobs = {{"CPUPower", 0u}, {"GPUPower", 1u}};
    const auto change = publisher.apply(readout, false);
    EXPECT_EQ(ReadoutChange::Kind::Updated, change.kind);
    EXPECT_EQ(
        (std::vector<std::string>{"DeviceId", "DeviceUUIDv8", "Knobs",
                                  "SchemaId", "SensorIds", "SensorPeriods"}),
        change.changed);

    const auto* entry = publisher.find(kIdentity);
    ASSERT_NE(nullptr, entry);
    EXPECT_EQ(kPath, entry->path);
    EXPECT_EQ(0x1649u, entry->object->schemaId());
    EXPECT_EQ(readout.deviceUuidv8, entry->object->deviceUUIDv8());
    EXPECT_EQ("FFFFFFFF", entry->object->deviceId());
    EXPECT_EQ((std::vector<int32_t>{7}), entry->object->sensorIds());
    const Periods periods{{7, 999}};
    EXPECT_EQ(periods, entry->object->sensorPeriods());
    const std::vector<std::tuple<std::string, uint32_t>> knobs{
        {"CPUPower", 0u}, {"GPUPower", 1u}};
    EXPECT_EQ(knobs, entry->object->knobs());
}

TEST_F(NstReadoutTest, ChangedUrnRepublishesTheObjectAtTheNewPath)
{
    ASSERT_EQ(ReadoutChange::Kind::Created,
              publisher.apply(cpuReadout(), false).kind);

    auto readout = cpuReadout();
    readout.deviceUuidv8 = "00001648-0000-8000-8000-0123456789cd";
    const auto change = publisher.apply(readout, false);
    EXPECT_EQ(ReadoutChange::Kind::Created, change.kind);
    ASSERT_EQ(1u, publisher.size());
    const auto* entry = publisher.find(kIdentity);
    ASSERT_NE(nullptr, entry);
    EXPECT_EQ(readoutObjectPath(readout.deviceUuidv8), entry->path);
    EXPECT_NE(kPath, entry->path);
}

TEST(NstReadoutNoResolver, WithoutAResolverNoIdentityIsPublished)
{
    auto bus = sdbusplus::bus::new_default();
    ReadoutPublisher publisher(bus, nullptr);
    EXPECT_EQ(ReadoutChange::Kind::Skipped,
              publisher.apply(cpuReadout(), false).kind);
    EXPECT_EQ(0u, publisher.size());
    EXPECT_EQ(1u, publisher.skippedIdentities());
}

TEST_F(NstReadoutTest, SubscribingWithoutAModuleIsHarmless)
{
    // No NST module exists in the unit test process: the library keeps no
    // subscription and calls nothing back.
    EXPECT_NO_THROW(publisher.subscribe());
    EXPECT_EQ(0u, publisher.size());
}
