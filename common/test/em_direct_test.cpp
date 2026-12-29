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
#include "common/em_direct.hpp"

#include <cerrno>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

using namespace pldm::utils;
using namespace pldm::utils::em_direct;
using Names = std::vector<std::string>;

namespace
{

constexpr auto fwDevIntf =
    "xyz.openbmc_project.Configuration.PLDMFirmwareDevice";
constexpr auto compIntf =
    "xyz.openbmc_project.Configuration.PLDMFirmwareDevice.Components0";
constexpr auto nvDevIntf = "xyz.openbmc_project.Configuration.NvDevice";
constexpr auto otherIntf = "xyz.openbmc_project.Inventory.Item";

constexpr auto inventory = "/xyz/openbmc_project/inventory";
constexpr auto cx0 = "/xyz/openbmc_project/inventory/system/board/CX_0/CX_0";
constexpr auto cx1 = "/xyz/openbmc_project/inventory/system/board/CX_1/CX_1";
constexpr auto sma = "/xyz/openbmc_project/inventory/system/nvdevice/SMA";

static ObjectValueTree sampleTree()
{
    PropertyMap name{{"Name", std::string("n")}};
    ObjectValueTree tree;
    tree[sdbusplus::object_path(cx0)] = {
        {fwDevIntf, name},
        {compIntf, {{"ComponentIdentifier", uint16_t{7}}}},
        {otherIntf, {}}};
    tree[sdbusplus::object_path(cx1)] = {{fwDevIntf, name}};
    tree[sdbusplus::object_path(sma)] = {{nvDevIntf, name}};
    return tree;
}

static size_t hits(const std::string& root, int depth, const Names& ifaces)
{
    return Snapshot(sampleTree()).subtree(root, depth, ifaces).size();
}

} // namespace

TEST(EmDirectSnapshot, SubtreeSelectsByFilterAndListsEveryInterface)
{
    auto found = Snapshot(sampleTree()).subtree(inventory, 0, {fwDevIntf});
    ASSERT_EQ(found.size(), 2u);
    for (const auto& [path, services] : found)
    {
        ASSERT_EQ(services.size(), 1u);
        EXPECT_EQ(services[0].first, emService);
        // the filter only selects: cx0 is listed with all it carries
        const Names expected = path == cx0
                                   ? Names{fwDevIntf, compIntf, otherIntf}
                                   : Names{fwDevIntf};
        EXPECT_EQ(services[0].second, expected);
    }
}

TEST(EmDirectSnapshot, SubtreeRootDepthAndTrailingSlashesAsTheMapper)
{
    const std::string system = "/xyz/openbmc_project/inventory/system";
    // the search root itself is not part of its subtree
    EXPECT_EQ(hits(cx0, 0, {fwDevIntf}), 0u);
    EXPECT_EQ(hits(std::string(cx0) + "/", 0, {fwDevIntf}), 0u);
    // a path prefix that is not a parent matches nothing
    EXPECT_EQ(hits(system + "/boar", 0, {fwDevIntf}), 0u);
    // depth counts the path elements below the root
    EXPECT_EQ(hits(system, 3, {fwDevIntf}), 2u);
    EXPECT_EQ(hits(system, 2, {fwDevIntf}), 0u);
    EXPECT_EQ(hits(system + "/", 3, {fwDevIntf}), 2u);
    // trailing slashes of the root are ignored, "/" is the whole tree
    EXPECT_EQ(hits(system + "/board/", 0, {fwDevIntf}), 2u);
    EXPECT_EQ(hits("/", 0, {fwDevIntf, nvDevIntf}), 3u);
}

TEST(EmDirectSnapshot, ObjectLookups)
{
    Snapshot snap(sampleTree());
    const auto* props = snap.properties(cx0, compIntf);
    ASSERT_NE(props, nullptr);
    EXPECT_EQ(std::get<uint16_t>(props->at("ComponentIdentifier")), 7);
    EXPECT_EQ(snap.properties(cx1, compIntf), nullptr);
    EXPECT_EQ(snap.properties("/no/such/object", fwDevIntf), nullptr);
    EXPECT_TRUE(snap.hasObject(cx0));
    EXPECT_FALSE(snap.hasObject("/no/such/object"));
    EXPECT_EQ(snap.size(), 3u);

    // any match selects the object; everything it carries is reported
    EXPECT_EQ(snap.implementedInterfaces(cx0, {nvDevIntf, compIntf}),
              (Names{fwDevIntf, compIntf, otherIntf}));
    EXPECT_TRUE(snap.implementedInterfaces(cx0, {nvDevIntf}).empty());
    EXPECT_TRUE(
        snap.implementedInterfaces("/no/such/object", {fwDevIntf}).empty());
}

class EmDirectCache : public testing::Test
{
  protected:
    std::unique_ptr<Cache> makeCache(std::chrono::milliseconds interval)
    {
        return std::make_unique<Cache>(
            [this]() {
                ++fetches;
                if (failNext)
                {
                    throw sdbusplus::exception::SdBusError(
                        EHOSTUNREACH, "entity-manager is not up");
                }
                return sampleTree();
            },
            interval, [this](const std::exception&) { ++failures; });
    }

    int fetches = 0;
    int failures = 0;
    bool failNext = false;
};

TEST_F(EmDirectCache, FetchesOnceAndInvalidationFetchesAgain)
{
    auto cache = makeCache(std::chrono::hours(1));
    auto first = cache->get();
    EXPECT_EQ(first.get(), cache->get().get());
    EXPECT_EQ(fetches, 1);

    cache->invalidate();
    EXPECT_NE(first.get(), cache->get().get());
    EXPECT_EQ(fetches, 2);
    // a snapshot already handed out stays usable
    EXPECT_TRUE(first->hasObject(cx0));
}

TEST_F(EmDirectCache, ReadsNeverFetchAgainOnTheirOwn)
{
    auto cache = makeCache(std::chrono::milliseconds(0));
    for (int i = 0; i < 3; ++i)
    {
        EXPECT_FALSE(cache->get()->hasObject("/not/yet"));
        EXPECT_TRUE(cache->get()->hasObject(cx0));
    }
    EXPECT_EQ(fetches, 1);
}

TEST_F(EmDirectCache, UnreachableEntityManagerReadsAsNoConfiguration)
{
    auto cache = makeCache(std::chrono::hours(1));
    failNext = true;
    // no throw, no objects, reported once, and not fetched again in time
    EXPECT_EQ(cache->get()->size(), 0u);
    EXPECT_EQ(cache->get()->size(), 0u);
    EXPECT_EQ(failures, 1);
    EXPECT_EQ(fetches, 1);

    // an entity-manager signal invalidates: look again right away
    failNext = false;
    cache->invalidate();
    EXPECT_TRUE(cache->get()->hasObject(cx0));
}

TEST_F(EmDirectCache, ReachableReportsTheAnswerJustGiven)
{
    auto cache = makeCache(std::chrono::milliseconds(0));
    failNext = true;
    EXPECT_EQ(cache->get()->size(), 0u);
    EXPECT_FALSE(cache->reachable());

    // entity-manager answers after the failed read: the empty answer the
    // caller already holds must not be reported as a reachable one
    failNext = false;
    const auto before = fetches;
    EXPECT_FALSE(cache->reachable());
    EXPECT_EQ(fetches, before);
    EXPECT_TRUE(cache->get()->hasObject(cx0));
    EXPECT_TRUE(cache->reachable());
}

TEST(EmDirectSnapshot, EmptyFilterSelectsEveryObject)
{
    EXPECT_EQ(hits(inventory, 0, {}), 3u);
}

TEST_F(EmDirectCache, UnreadableReadsAreCountedWhenTheyHappen)
{
    auto cache = makeCache(std::chrono::hours(1));
    failNext = true;
    const auto before = cache->unreadableReads();
    cache->get();
    EXPECT_EQ(cache->unreadableReads(), before + 1);

    // another caller's later successful read does not undo the count
    failNext = false;
    cache->invalidate();
    cache->get();
    EXPECT_TRUE(cache->reachable());
    EXPECT_EQ(cache->unreadableReads(), before + 1);
}

TEST_F(EmDirectCache, ChangesAreCounted)
{
    auto cache = makeCache(std::chrono::hours(1));
    const auto before = cache->changeCount();
    cache->invalidate();
    cache->invalidate();
    EXPECT_EQ(cache->changeCount(), before + 2);
}

TEST_F(EmDirectCache, UnreachableReadsRunAgainOnTheNextChange)
{
    auto cache = makeCache(std::chrono::hours(1));
    failNext = true;
    EXPECT_FALSE(cache->reachable());

    int retried = 0;
    cache->onChange([&]() { ++retried; });
    EXPECT_EQ(retried, 0);

    // a change hands the retries out, once, and the next read looks again
    failNext = false;
    for (const auto& retry : cache->invalidate())
    {
        retry();
    }
    EXPECT_EQ(retried, 1);
    EXPECT_TRUE(cache->reachable());
    EXPECT_TRUE(cache->invalidate().empty());
}

TEST_F(EmDirectCache, FailedFetchesAreRetriedAfterTheInterval)
{
    auto cache = makeCache(std::chrono::milliseconds(0));
    failNext = true;
    EXPECT_EQ(cache->get()->size(), 0u);
    failNext = false;
    EXPECT_TRUE(cache->get()->hasObject(cx0));
    EXPECT_EQ(failures, 1);
    EXPECT_EQ(fetches, 2);
}

TEST_F(EmDirectCache, SignalsUpdateTheMapWithoutFetching)
{
    auto cache = makeCache(std::chrono::hours(1));
    cache->get();
    const std::string added = "/xyz/openbmc_project/inventory/system/New";

    cache->interfacesAdded(added, {{nvDevIntf, {{"Name", std::string("x")}}}});
    cache->interfacesAdded(
        cx1, {{compIntf, {{"ComponentIdentifier", uint16_t{9}}}}});
    EXPECT_EQ(cache->get()->implementedInterfaces(added, {nvDevIntf}),
              (Names{nvDevIntf}));
    // the interfaces of an object that was there are kept
    EXPECT_EQ(cache->get()->implementedInterfaces(cx1, {compIntf}),
              (Names{fwDevIntf, compIntf}));

    cache->propertiesChanged(cx0, compIntf,
                             {{"ComponentIdentifier", uint16_t{8}}}, {});
    EXPECT_EQ(
        std::get<uint16_t>(
            cache->get()->properties(cx0, compIntf)->at("ComponentIdentifier")),
        8);

    cache->interfacesRemoved(cx0, {compIntf});
    EXPECT_EQ(cache->get()->properties(cx0, compIntf), nullptr);
    EXPECT_TRUE(cache->get()->hasObject(cx0));
    // an object without interfaces is gone, and removing what is not there
    // is no error
    cache->interfacesRemoved(added, {nvDevIntf, "not.there"});
    cache->interfacesRemoved("/no/such/object", {nvDevIntf});
    EXPECT_FALSE(cache->get()->hasObject(added));
    EXPECT_EQ(fetches, 1);
}

TEST_F(EmDirectCache, AReaderKeepsTheMapItHolds)
{
    auto cache = makeCache(std::chrono::hours(1));
    auto held = cache->get();
    cache->interfacesRemoved(cx1, {fwDevIntf});
    EXPECT_TRUE(held->hasObject(cx1));
    EXPECT_FALSE(cache->get()->hasObject(cx1));
}

TEST_F(EmDirectCache, ASignalThatCannotBeAppliedReadsTheMapAgain)
{
    auto cache = makeCache(std::chrono::hours(1));
    cache->get();
    EXPECT_EQ(fetches, 1);

    // a property that was invalidated has no value in the signal
    cache->propertiesChanged(cx0, compIntf, {}, {"ComponentIdentifier"});
    cache->get();
    EXPECT_EQ(fetches, 2);

    // an interface or object the map does not have
    cache->propertiesChanged(cx0, nvDevIntf, {{"Name", std::string("x")}}, {});
    cache->get();
    EXPECT_EQ(fetches, 3);
    cache->propertiesChanged("/no/such/object", nvDevIntf, {}, {});
    cache->get();
    EXPECT_EQ(fetches, 4);
}

TEST_F(EmDirectCache, APropertyChangeToTheSameValueIsNoChange)
{
    auto cache = makeCache(std::chrono::hours(1));
    auto held = cache->get();
    const auto same = *held->properties(cx0, compIntf);
    int retried = 0;
    cache->onChange([&]() { ++retried; });
    const auto changesBefore = cache->changeCount();

    // what EM sends after InterfacesAdded: each property again, unchanged
    for (const auto& [name, value] : same)
    {
        EXPECT_TRUE(cache->propertiesChanged(cx0, compIntf, {{name, value}}, {})
                        .empty());
    }
    EXPECT_EQ(cache->changeCount(), changesBefore);
    EXPECT_EQ(cache->get().get(), held.get());
    EXPECT_EQ(retried, 0);

    // a new value, or a property the map lacks, is a change
    auto retries = cache->propertiesChanged(
        cx0, compIntf, {{"ComponentIdentifier", uint16_t{77}}}, {});
    EXPECT_EQ(retries.size(), 1u);
    EXPECT_EQ(cache->changeCount(), changesBefore + 1);
    EXPECT_TRUE(
        cache
            ->propertiesChanged(cx0, compIntf, {{"Brand New", uint16_t{1}}}, {})
            .empty());
    EXPECT_EQ(cache->changeCount(), changesBefore + 2);
}

TEST(EmDirectCacheTiming, ASlowFailureDoesNotUseUpTheRetryInterval)
{
    int fetches = 0;
    Cache cache(
        [&]() -> ObjectValueTree {
            ++fetches;
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            throw sdbusplus::exception::SdBusError(ETIMEDOUT, "hung");
        },
        std::chrono::milliseconds(30), [](const std::exception&) {});
    cache.get();
    // the interval counts from the end of the failed call
    cache.get();
    EXPECT_EQ(fetches, 1);
}

TEST_F(EmDirectCache, SignalsRunTheRetriesAndBeforeTheFirstReadDropNothing)
{
    auto cache = makeCache(std::chrono::hours(1));
    int retried = 0;
    // no map yet: there is nothing to update, the first read has it all
    cache->onChange([&]() { ++retried; });
    for (const auto& retry : cache->interfacesAdded(cx0, {{nvDevIntf, {}}}))
    {
        retry();
    }
    EXPECT_EQ(retried, 1);
    EXPECT_EQ(fetches, 0);
    cache->get();
    EXPECT_EQ(fetches, 1);

    cache->onChange([&]() { ++retried; });
    for (const auto& retry : cache->interfacesRemoved(cx1, {fwDevIntf}))
    {
        retry();
    }
    EXPECT_EQ(retried, 2);
}

TEST_F(EmDirectCache, RemovalsAndChangesBeforeTheFirstReadFetchLater)
{
    auto cache = makeCache(std::chrono::hours(1));
    EXPECT_TRUE(cache->interfacesRemoved(cx1, {fwDevIntf}).empty());
    EXPECT_TRUE(cache->propertiesChanged(cx0, compIntf, {}, {}).empty());
    EXPECT_EQ(fetches, 0);
    EXPECT_TRUE(cache->get()->hasObject(cx1));
    EXPECT_EQ(fetches, 1);
}

TEST(EmDirectConfiguredBy, OnlyAnUnpublishedAssociationIsNoError)
{
    EXPECT_TRUE(notPublishedYet("org.freedesktop.DBus.Error.UnknownObject"));
    EXPECT_TRUE(notPublishedYet("org.freedesktop.DBus.Error.UnknownInterface"));
    EXPECT_TRUE(notPublishedYet("org.freedesktop.DBus.Error.InvalidArgs"));
    EXPECT_FALSE(notPublishedYet("org.freedesktop.DBus.Error.NoReply"));
    EXPECT_FALSE(notPublishedYet(""));
    EXPECT_FALSE(notPublishedYet(nullptr));
}

TEST(EmDirectConfiguredBy, ResolvesConfiguredByTargetsInTheSnapshot)
{
    using Associations =
        std::vector<std::tuple<std::string, std::string, std::string>>;
    Cache cache([]() { return sampleTree(); });
    const std::string system = "/xyz/openbmc_project/inventory/system";
    const PropertyValue value = Associations{
        {"configured_by", "configures", cx0},
        {"configured_by", "configures", sma},
        {"configured_by", "configures", "/xyz/openbmc_project/inventory/no"},
        {"configured_by", "configures", "/elsewhere/CX_1"},
        {"contained_by", "contains", cx1}};

    auto found = resolveConfiguredBy(value, system, 0, {fwDevIntf}, cache);
    // sma has no firmware device record, the unknown object is not in the
    // snapshot, /elsewhere is not under the root and contained_by is another
    // association
    ASSERT_EQ(found.size(), 1u);
    ASSERT_TRUE(found.contains(cx0));
    const Names all{fwDevIntf, compIntf, otherIntf};
    EXPECT_EQ(found.at(cx0).at(emService), all);

    // the interface selecting an object is its own, not the first one found
    found = resolveConfiguredBy(value, system, 0, {nvDevIntf}, cache);
    ASSERT_EQ(found.size(), 1u);
    EXPECT_TRUE(found.contains(sma));

    // a depth that does not reach the objects selects none
    EXPECT_TRUE(
        resolveConfiguredBy(value, system, 1, {fwDevIntf}, cache).empty());
}

TEST(EmDirectConfiguredBy, ANonAssociationValueGivesNothing)
{
    Cache cache([]() { return sampleTree(); });
    EXPECT_TRUE(resolveConfiguredBy(PropertyValue{std::string("x")}, inventory,
                                    0, {fwDevIntf}, cache)
                    .empty());
    EXPECT_TRUE(
        resolveConfiguredBy(PropertyValue{}, inventory, 0, {}, cache).empty());
}
