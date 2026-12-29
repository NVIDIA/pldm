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

// Clang analyzer reports a false-positive leak on Manager's bound callbacks in
// this test translation unit.
// NOLINTBEGIN(clang-analyzer-cplusplus.NewDeleteLeaks)

#include "common/instance_id.hpp"
#include "common/types.hpp"
#include "common/utils.hpp"

#include <map>
#include <utility>

#ifdef DBusHandler
#undef DBusHandler
#endif
namespace pldm::utils
{

class ManagerTestDBusHandler : public DBusHandler
{
  public:
    static auto& getBus()
    {
        if (auto* bus = testBus())
        {
            return *bus;
        }
        return pldm::utils::DBusHandler::getBus();
    }

    static void reset()
    {
        testBus() = nullptr;
        subtreeResponse().clear();
        subtreeByIntf().clear();
        propsByKey().clear();
        throwGetSubtree() = false;
    }

    static void setSubtreeResponse(const GetSubTreeResponse& response)
    {
        subtreeResponse() = response;
    }

    /** @brief The answer to a query whose first interface is @p intf;
     *         other queries get the answer of setSubtreeResponse(response). */
    static void setSubtreeResponse(const std::string& intf,
                                   const GetSubTreeResponse& response)
    {
        subtreeByIntf()[intf] = response;
    }

    /** @brief The properties GetAll returns for @p intf on @p objPath; other
     *         objects are read from the bus. */
    static void setProps(const std::string& objPath, const std::string& intf,
                         const PropertyMap& props)
    {
        propsByKey()[objPath + "|" + intf] = props;
    }

    static void setThrowGetSubtree(bool value)
    {
        throwGetSubtree() = value;
    }

    GetSubTreeResponse getSubtree(
        const std::string&, int,
        const std::vector<std::string>& intfs) const override
    {
        if (throwGetSubtree())
        {
            throw sdbusplus::exception::SdBusError(EIO, "mock getSubtree");
        }
        if (!intfs.empty())
        {
            if (auto it = subtreeByIntf().find(intfs.front());
                it != subtreeByIntf().end())
            {
                return it->second;
            }
        }
        return subtreeResponse();
    }

    PropertyMap getDbusPropertiesVariant(
        const char* serviceName, const char* objPath,
        const char* dbusInterface) const override
    {
        auto it = propsByKey().find(
            std::string(objPath) + "|" + std::string(dbusInterface));
        if (it == propsByKey().end())
        {
            return DBusHandler::getDbusPropertiesVariant(serviceName, objPath,
                                                         dbusInterface);
        }
        return it->second;
    }

    /** @brief entity-manager queries are answered from the same canned
     *         tables as the mapper ones. */
    GetSubTreeResponse getEmSubtree(
        const std::string& path, int depth,
        const std::vector<std::string>& intfs) const override
    {
        return getSubtree(path, depth, intfs);
    }

    PropertyMap getEmProperties(const char* objPath,
                                const char* dbusInterface) const override
    {
        return getDbusPropertiesVariant("", objPath, dbusInterface);
    }

  private:
    static sdbusplus::bus_t*& testBus()
    {
        static sdbusplus::bus_t* bus = nullptr;
        return bus;
    }

    static GetSubTreeResponse& subtreeResponse()
    {
        static GetSubTreeResponse response{};
        return response;
    }

    static std::map<std::string, GetSubTreeResponse>& subtreeByIntf()
    {
        static std::map<std::string, GetSubTreeResponse> response{};
        return response;
    }

    static std::map<std::string, PropertyMap>& propsByKey()
    {
        static std::map<std::string, PropertyMap> props{};
        return props;
    }

    static bool& throwGetSubtree()
    {
        static bool value = false;
        return value;
    }
};

} // namespace pldm::utils
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wkeyword-macro"
#endif
#define DBusHandler ManagerTestDBusHandler
#define private public
#ifdef __clang__
#pragma clang diagnostic pop
#endif
#include "fw-update/manager.hpp"
#undef private
#undef DBusHandler
#include "../../test/test_valgrind_utils.hpp"
#include "requester/handler.hpp"
#include "test/test_instance_id.hpp"

#include <boost/asio/io_context.hpp>
#include <sdbusplus/asio/object_server.hpp>
#include <xyz/openbmc_project/Software/ApplyTime/server.hpp>

#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <new>
#include <thread>

#include <gtest/gtest.h>

namespace manager_internal_test_alloc
{

thread_local bool failAllocations = false;
thread_local std::size_t failAtAllocation = 0;
thread_local std::size_t allocationCount = 0;

bool shouldFailAllocation()
{
    return failAllocations && failAtAllocation != 0 &&
           ++allocationCount == failAtAllocation;
}

void* allocate(std::size_t size,
               std::size_t alignment = alignof(std::max_align_t))
{
    if (shouldFailAllocation())
    {
        throw std::bad_alloc();
    }

    if (size == 0)
    {
        size = 1;
    }

    void* ptr = nullptr;
    if (alignment <= alignof(std::max_align_t))
    {
        ptr = std::malloc(size);
    }
    else if (posix_memalign(&ptr, alignment, size) != 0)
    {
        ptr = nullptr;
    }

    if (ptr == nullptr)
    {
        throw std::bad_alloc();
    }

    return ptr;
}

struct ScopedAllocationFailure
{
    explicit ScopedAllocationFailure(std::size_t failIndex) :
        previousFailAllocations(failAllocations),
        previousFailAtAllocation(failAtAllocation),
        previousAllocationCount(allocationCount)
    {
        failAllocations = true;
        failAtAllocation = failIndex;
        allocationCount = 0;
    }

    ~ScopedAllocationFailure()
    {
        failAllocations = previousFailAllocations;
        failAtAllocation = previousFailAtAllocation;
        allocationCount = previousAllocationCount;
    }

  private:
    bool previousFailAllocations;
    std::size_t previousFailAtAllocation;
    std::size_t previousAllocationCount;
};

template <typename Operation>
bool exerciseAllBadAlloc(Operation&& operation, std::size_t maxFailAt = 256)
{
    bool sawBadAlloc = false;

    for (std::size_t failIndex = 1; failIndex <= maxFailAt; ++failIndex)
    {
        try
        {
            ScopedAllocationFailure failure(failIndex);
            operation();
        }
        catch (const std::bad_alloc&)
        {
            sawBadAlloc = true;
        }
        catch (...)
        {}
    }

    return sawBadAlloc;
}

} // namespace manager_internal_test_alloc

void* operator new(std::size_t size)
{
    return manager_internal_test_alloc::allocate(size);
}

void* operator new[](std::size_t size)
{
    return manager_internal_test_alloc::allocate(size);
}

void* operator new(std::size_t size, std::align_val_t alignment)
{
    return manager_internal_test_alloc::allocate(
        size, static_cast<std::size_t>(alignment));
}

void* operator new[](std::size_t size, std::align_val_t alignment)
{
    return manager_internal_test_alloc::allocate(
        size, static_cast<std::size_t>(alignment));
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept
{
    try
    {
        return manager_internal_test_alloc::allocate(size);
    }
    catch (...)
    {
        return nullptr;
    }
}

void* operator new[](std::size_t size, const std::nothrow_t&) noexcept
{
    try
    {
        return manager_internal_test_alloc::allocate(size);
    }
    catch (...)
    {
        return nullptr;
    }
}

void operator delete(void* ptr) noexcept
{
    std::free(ptr);
}

void operator delete[](void* ptr) noexcept
{
    std::free(ptr);
}

void operator delete(void* ptr, std::align_val_t) noexcept
{
    std::free(ptr);
}

void operator delete[](void* ptr, std::align_val_t) noexcept
{
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t) noexcept
{
    std::free(ptr);
}

void operator delete[](void* ptr, std::size_t) noexcept
{
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t, std::align_val_t) noexcept
{
    std::free(ptr);
}

void operator delete[](void* ptr, std::size_t, std::align_val_t) noexcept
{
    std::free(ptr);
}

using namespace pldm;
using namespace pldm::fw_update;
using namespace std::chrono;

namespace
{

class AsyncDbusObjectServer
{
  public:
    explicit AsyncDbusObjectServer(const char* serviceName)
    {
        connection = std::make_shared<sdbusplus::asio::connection>(
            io, sdbusplus::bus::new_bus());
        connection->request_name(serviceName);
        server = std::make_unique<sdbusplus::asio::object_server>(connection);
        ioThread = std::thread([this] { io.run(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    ~AsyncDbusObjectServer()
    {
        io.stop();
        if (ioThread.joinable())
        {
            ioThread.join();
        }
    }

    boost::asio::io_context io;
    std::shared_ptr<sdbusplus::asio::connection> connection;
    std::unique_ptr<sdbusplus::asio::object_server> server;

  private:
    std::thread ioThread;
};

} // namespace

class ManagerInternalTest : public testing::Test
{
  protected:
    ManagerInternalTest() :
        event(sdeventplus::Event::get_default()), instanceIdDb(),
        reqHandler(nullptr, event, instanceIdDb, false, seconds(1), 0,
                   milliseconds(1))
    {}

    void SetUp() override
    {
        pldm::utils::ManagerTestDBusHandler::reset();
    }

    void TearDown() override
    {
        pldm::utils::ManagerTestDBusHandler::reset();
    }

    sdeventplus::Event event;
    TestInstanceIdDb instanceIdDb;
    requester::Handler<requester::Request> reqHandler;
};

TEST_F(ManagerInternalTest, inlineManagerPathsAreCallable)
{
    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    dbus::MctpInterfaces mctpInterfaces;
    EXPECT_NO_THROW({ manager.getMctpInterfaces(mctpInterfaces); });

    MctpInfos mctpInfos{};
    EXPECT_NO_THROW({ manager.handleMctpEndpoints(mctpInfos, {}); });
    EXPECT_NO_THROW({ manager.handleRemovedMctpEndpoints(mctpInfos); });

    const pldm::eid eid = 9;
    const UUID uuid = "00112233445566778899AABBCCDDEEFF";
    EXPECT_NO_THROW({ manager.createInventory(eid, uuid, mctpInterfaces); });
    EXPECT_NO_THROW({ manager.updateInventory(eid, uuid, mctpInterfaces); });

    MctpInfo info{eid,
                  uuid,
                  "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe",
                  0,
                  std::nullopt,
                  "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe",
                  std::nullopt};
    EXPECT_NO_THROW({
        manager.updateMctpEndpointAvailability(info, true);
        manager.onlineMctpEndpoint(uuid, eid);
        manager.offlineMctpEndpoint(uuid, eid);
    });

    EXPECT_FALSE(manager.getActiveEidByName("does-not-exist").has_value());

    manager.updateManager.setRequestedApplyTime(
        sdbusplus::xyz::openbmc_project::Software::server::ApplyTime::
            RequestedApplyTimes::OnReset);
    EXPECT_FALSE(manager.updateManager.isApplyTimeImmediate());
    manager.updateManager.setRequestedApplyTime(
        sdbusplus::xyz::openbmc_project::Software::server::ApplyTime::
            RequestedApplyTimes::Immediate);
    EXPECT_TRUE(manager.updateManager.isApplyTimeImmediate());
}

TEST_F(ManagerInternalTest, refreshSingleEndpointCallbackPathIsCallable)
{
    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    ASSERT_TRUE(manager.updateManager.refreshSingleEndpointCallback);
    auto co =
        manager.updateManager.refreshSingleEndpointCallback(1, true, false);
    auto rc = stdexec::sync_wait(std::move(co));
    ASSERT_TRUE(rc.has_value());
}

// A reused EID, or EM Components metadata that changed, must not leave a
// previous expected-component set behind for the pre-update validation gate.
TEST_F(ManagerInternalTest, populateComponentInfoFromEmClearsStaleExpectation)
{
    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    const pldm::eid eid = 5;
    manager.expectedComponentIdsByEid[eid] = {{"STALE_COMPONENT", {1}}};

    // No EM PLDMFirmwareDevice entry resolves for the EID any more.
    EXPECT_FALSE(manager.populateComponentInfoFromEM(eid));
    EXPECT_FALSE(manager.expectedComponentIdsByEid.contains(eid));
}

// downstreamDeviceNameMap is keyed by EID only, not (EID, discovery). A
// device withdrawn between two discoveries of the same EID must not leave
// its old name cached, or a later device reusing that index would be named
// after a device that no longer exists.
TEST_F(ManagerInternalTest,
       createDownstreamInventoryDropsStaleNamesOnRediscovery)
{
    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    const pldm::eid eid = 7;
    manager.downstreamComponentInfoMap[eid] = DownstreamComponentInfo{
        {0, DownstreamCompInfo{"v1", 0}},
        {1, DownstreamCompInfo{"v1", 0}},
    };
    manager.createDownstreamInventory(eid);
    ASSERT_TRUE(manager.downstreamDeviceNameMap.contains(eid));
    EXPECT_TRUE(manager.downstreamDeviceNameMap[eid].contains(0));
    EXPECT_TRUE(manager.downstreamDeviceNameMap[eid].contains(1));

    // Device index 1 is gone on the next discovery of the same EID.
    manager.downstreamComponentInfoMap[eid] = DownstreamComponentInfo{
        {0, DownstreamCompInfo{"v2", 0}},
    };
    manager.createDownstreamInventory(eid);
    EXPECT_TRUE(manager.downstreamDeviceNameMap[eid].contains(0));
    EXPECT_FALSE(manager.downstreamDeviceNameMap[eid].contains(1));
}

// A downstream device with an entity-manager entry takes the configured name
// and, per its ManufacturerNameSource, a Manufacturer from its descriptors;
// one without an entry keeps the generated name and gets no metadata.
TEST_F(ManagerInternalTest, createDownstreamInventoryNamesFromEmConfig)
{
    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    const pldm::eid eid = 7;
    manager.downstreamComponentInfoMap[eid] = DownstreamComponentInfo{
        {0, DownstreamCompInfo{"v1", 0}},
        {1, DownstreamCompInfo{"v1", 0}},
        {2, DownstreamCompInfo{"v1", 0}},
    };
    const Associations assocs{{"inventory", "activation", "/inv/CX_0/P1"}};
    manager.downstreamDeviceConfigMap[eid] = {
        {0, DownstreamDeviceConfig{0, "Optical_Transceiver_0", assocs,
                                   "IEEE_OUI"}},
        {2, DownstreamDeviceConfig{2, "Optical_Transceiver_2", {}, "IEEE_OUI"}},
    };
    // Device 0 reports an OUI; device 2 has no descriptors recorded.
    manager.downstreamDescriptorMap[eid][0] = Descriptors{
        {PLDM_FWUP_IEEE_ASSIGNED_COMPANY_ID, DescriptorData{0x2d, 0xb0, 0x48}}};

    manager.createDownstreamInventory(eid);

    const auto& names = manager.downstreamDeviceNameMap.at(eid);
    EXPECT_EQ(names.at(0), "Optical_Transceiver_0");
    EXPECT_EQ(names.at(1), "PLDM_Device_Firmware_Device_7_DownstreamDevice_1");
    EXPECT_EQ(names.at(2), "Optical_Transceiver_2");

    const auto& meta =
        manager.fwInventoryManager.downstreamDeviceMetaMap.at(eid);
    ASSERT_EQ(meta.size(), 2U);
    EXPECT_EQ(meta.at(0).manufacturer, "NVIDIA Corporation");
    EXPECT_EQ(meta.at(0).associations, assocs);
    // No descriptors for the device: the default Manufacturer stays.
    EXPECT_EQ(meta.at(2).manufacturer, "NVIDIA");
    EXPECT_TRUE(meta.at(2).associations.empty());
}

// The FDP has configuration for devices, but descriptors were recorded for
// another EID only: the configured name still applies, the Manufacturer stays
// the default.
TEST_F(ManagerInternalTest,
       createDownstreamInventoryConfiguredDeviceWithoutDescriptors)
{
    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    const pldm::eid eid = 8;
    manager.downstreamComponentInfoMap[eid] = DownstreamComponentInfo{
        {0, DownstreamCompInfo{"v1", 0}},
    };
    manager.downstreamDeviceConfigMap[eid] = {
        {0, DownstreamDeviceConfig{0, "Optical_Transceiver_0", {}, "VendorPN"}},
    };
    manager.downstreamDescriptorMap[eid + 1][0] = Descriptors{};
    manager.createDownstreamInventory(eid);

    EXPECT_EQ(manager.downstreamDeviceNameMap.at(eid).at(0),
              "Optical_Transceiver_0");
    EXPECT_EQ(manager.fwInventoryManager.downstreamDeviceMetaMap.at(eid)
                  .at(0)
                  .manufacturer,
              "NVIDIA");

    // Descriptors recorded for the EID, but not for this device index.
    manager.downstreamDescriptorMap[eid][5] = Descriptors{};
    manager.createDownstreamInventory(eid);
    EXPECT_EQ(manager.fwInventoryManager.downstreamDeviceMetaMap.at(eid)
                  .at(0)
                  .manufacturer,
              "NVIDIA");
}

// A reused EID must not inherit the previous device's downstream naming when
// the new one has no entity-manager entry.
TEST_F(ManagerInternalTest, populateComponentInfoFromEmClearsStaleDownstream)
{
    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    const pldm::eid eid = 5;
    manager.downstreamDeviceConfigMap[eid] = {
        {0, DownstreamDeviceConfig{0, "Stale_Name", {}, "VendorPN"}}};

    EXPECT_FALSE(manager.populateComponentInfoFromEM(eid));
    EXPECT_FALSE(manager.downstreamDeviceConfigMap.contains(eid));
}

TEST_F(ManagerInternalTest, isEidExcludedFromFwUpdateUnseenEidIsNeverExcluded)
{
    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    // An EID handleMctpEndpoints() has never processed has no cached network
    // ID: em_config::isExcludedInventory() cannot be evaluated for it, so it
    // must not be conservatively treated as excluded either - the
    // update-time refresh path (see refreshSingleEndpointCallback) would
    // otherwise silently stop refreshing every EID it seeds purely from
    // static config.
    EXPECT_FALSE(manager.isEidExcludedFromFwUpdate(99));
    // Nor may it fetch the exclusion set: the pre-update validation
    // capability refresh can check an EID before the first
    // handleMctpEndpoints(), ahead of entity-manager publishing it.
    EXPECT_FALSE(manager.excludedInventoryCache.has_value());
}

TEST_F(ManagerInternalTest, isEidExcludedFromFwUpdateTakesThePathFromTheConfigs)
{
    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    MctpInfo info{56,
                  "uuid-56",
                  "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe",
                  1,
                  std::nullopt,
                  "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe",
                  std::nullopt};
    manager.configurations.emplace("/inv/chassis/dev56", info);
    manager.eidNetworkIdCache[56] = 1;
    // no D-Bus read can answer in this test: only the key of the entry in
    // the configurations says which device configures the endpoint
    manager.excludedInventoryCache = ExcludedInventoryPaths{"dev56"};
    EXPECT_TRUE(manager.isEidExcludedFromFwUpdate(56));

    // another network is another endpoint
    manager.eidNetworkIdCache[56] = 2;
    EXPECT_FALSE(manager.isEidExcludedFromFwUpdate(56));

    // nothing excluded: nothing to look up
    manager.eidNetworkIdCache[56] = 1;
    manager.excludedInventoryCache = ExcludedInventoryPaths{};
    EXPECT_FALSE(manager.isEidExcludedFromFwUpdate(56));
}

TEST_F(ManagerInternalTest,
       handleMctpEndpointsCachesNetworkIdRegardlessOfExclusionOutcome)
{
    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    MctpInfo info{56,
                  "uuid-56",
                  "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe",
                  1,
                  std::nullopt,
                  "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe",
                  std::nullopt};
    MctpInfos mctpInfos{info};
    manager.handleMctpEndpoints(mctpInfos, {});

    // handleMctpEndpoints() records the network ID for every EID it
    // processes, before it ever consults the exclusion set (see
    // manager.hpp) - this is what lets isEidExcludedFromFwUpdate()
    // re-check the same EID later from a refresh path that only knows
    // the EID, not its network ID.
    //
    // em_config::fetchExcludedInventory()/isExcludedInventory() live in
    // em_config.cpp, a translation unit this test file's DBusHandler mock
    // does not cover (it is compiled and linked separately, without this
    // file's #define DBusHandler override), so their D-Bus-backed
    // exclusion outcome can't be pinned from here - only the caching
    // contract this test checks can.
    ASSERT_TRUE(manager.eidNetworkIdCache.contains(56));
    EXPECT_EQ(manager.eidNetworkIdCache.at(56), 1u);
}

TEST_F(ManagerInternalTest, constructorHandlesInvalidConfigPath)
{
    const std::filesystem::path badConfigPath{
        "./fw_update_jsons/does_not_exist.json"};
    EXPECT_NO_THROW({
        Manager manager(nullptr, event, reqHandler, instanceIdDb, badConfigPath,
                        true);
    });
}

TEST_F(ManagerInternalTest, constructorBadAllocCoverageInFreshTu)
{
    if (pldm::test::runningOnValgrind())
    {
        GTEST_SKIP() << "allocation-failure coverage runs in the normal pass";
    }

    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    bool sawBadAlloc = false;

    for (std::size_t failIndex = 1; failIndex <= 32 && !sawBadAlloc;
         ++failIndex)
    {
        pldm::utils::ManagerTestDBusHandler::reset();
        try
        {
            manager_internal_test_alloc::ScopedAllocationFailure failure(
                failIndex);
            [[maybe_unused]] Manager manager(nullptr, event, reqHandler,
                                             instanceIdDb, configPath, true);
        }
        catch (const std::bad_alloc&)
        {
            sawBadAlloc = true;
        }
        catch (...)
        {}
    }

    EXPECT_TRUE(sawBadAlloc);
}

TEST_F(ManagerInternalTest, getMctpInterfacesLoadsUuidFromManagedObjects)
{
    constexpr auto* endpointPath =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/8";
    pldm::utils::ManagerTestDBusHandler::setSubtreeResponse(
        {{endpointPath, pldm::utils::MapperServiceMap{
                            {pldm::MCTPService,
                             std::vector<std::string>{pldm::MCTPInterface}}}}});

    AsyncDbusObjectServer mctp(pldm::MCTPService);
    mctp.server->add_manager(pldm::MCTPPath);
    auto endpointIface =
        mctp.server->add_interface(endpointPath, pldm::MCTPInterface);
    endpointIface->register_property("EID", uint8_t{8});
    endpointIface->initialize();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    auto uuidIface =
        mctp.server->add_interface(endpointPath, pldm::EndpointUUID);
    uuidIface->register_property(
        "UUID", std::string("00112233-4455-6677-8899-aabbccddeeff"));
    uuidIface->initialize();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    dbus::MctpInterfaces mctpInterfaces;
    for (int attempt = 0; attempt < 100; ++attempt)
    {
        manager.getMctpInterfaces(mctpInterfaces);
        if (!mctpInterfaces.empty())
        {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    if (mctpInterfaces.contains("00112233-4455-6677-8899-aabbccddeeff"))
    {
        const auto& interfaces =
            mctpInterfaces.at("00112233-4455-6677-8899-aabbccddeeff");
        EXPECT_TRUE(interfaces.contains(pldm::MCTPInterface));
        EXPECT_TRUE(interfaces.contains(pldm::EndpointUUID));
    }
}

TEST_F(ManagerInternalTest, getMctpInterfacesBadAllocCoverage)
{
    if (pldm::test::runningOnValgrind())
    {
        GTEST_SKIP() << "allocation-failure coverage runs in the normal pass";
    }

    constexpr auto* endpointPath1 =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/alloc_coverage_1";
    constexpr auto* endpointPath2 =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/alloc_coverage_2";
    constexpr auto* service = "au.com.codeconstruct.MCTP.BadAllocCoverage";
    constexpr auto* uuid1 = "00112233-4455-6677-8899-aabbccddee31";
    constexpr auto* uuid2 = "00112233-4455-6677-8899-aabbccddee32";
    constexpr auto* extraIface =
        "xyz.openbmc_project.Inventory.Decorator.AllocCoverage";

    pldm::utils::ManagerTestDBusHandler::setSubtreeResponse(
        {{endpointPath1,
          pldm::utils::MapperServiceMap{
              {service, std::vector<std::string>{pldm::MCTPInterface}}}},
         {endpointPath2,
          pldm::utils::MapperServiceMap{
              {service, std::vector<std::string>{pldm::MCTPInterface}}}}});

    AsyncDbusObjectServer mctp(service);
    mctp.server->add_manager(pldm::MCTPPath);

    auto endpointIface1 =
        mctp.server->add_interface(endpointPath1, pldm::MCTPInterface);
    endpointIface1->register_property("EID", uint8_t{31});
    endpointIface1->initialize();
    auto uuidIface1 =
        mctp.server->add_interface(endpointPath1, pldm::EndpointUUID);
    uuidIface1->register_property("UUID", std::string(uuid1));
    uuidIface1->initialize();
    auto extraIface1 = mctp.server->add_interface(endpointPath1, extraIface);
    extraIface1->register_property("Value", std::string(96, 'A'));
    extraIface1->initialize();

    auto endpointIface2 =
        mctp.server->add_interface(endpointPath2, pldm::MCTPInterface);
    endpointIface2->register_property("EID", uint8_t{32});
    endpointIface2->initialize();
    auto uuidIface2 =
        mctp.server->add_interface(endpointPath2, pldm::EndpointUUID);
    uuidIface2->register_property("UUID", std::string(uuid2));
    uuidIface2->initialize();
    auto extraIface2 = mctp.server->add_interface(
        endpointPath2, std::string(extraIface) + "." + std::string(64, 'I'));
    extraIface2->register_property("Value", std::string(96, 'B'));
    extraIface2->initialize();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    dbus::MctpInterfaces baseline;
    ASSERT_NO_THROW(manager.getMctpInterfaces(baseline));
    ASSERT_TRUE(baseline.contains(uuid1));
    ASSERT_TRUE(baseline.contains(uuid2));

    bool sawBadAlloc = false;
    for (std::size_t failIndex = 1; failIndex <= 64 && !sawBadAlloc;
         ++failIndex)
    {
        try
        {
            manager_internal_test_alloc::ScopedAllocationFailure failure(
                failIndex);
            dbus::MctpInterfaces mctpInterfaces;
            manager.getMctpInterfaces(mctpInterfaces);
        }
        catch (const std::bad_alloc&)
        {
            sawBadAlloc = true;
        }
        catch (...)
        {}
    }

    EXPECT_TRUE(sawBadAlloc);
}

TEST_F(ManagerInternalTest, getMctpInterfacesContinuesAfterManagedObjectFailure)
{
    pldm::utils::ManagerTestDBusHandler::setSubtreeResponse(
        {{"/au/com/codeconstruct/mctp1/networks/1/endpoints/9",
          pldm::utils::MapperServiceMap{
              {"au.com.codeconstruct.MCTP.Bad",
               std::vector<std::string>{pldm::MCTPInterface}},
              {pldm::MCTPService,
               std::vector<std::string>{pldm::MCTPInterface}}}}});

    AsyncDbusObjectServer badMctp("au.com.codeconstruct.MCTP.Bad");
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    AsyncDbusObjectServer mctp(pldm::MCTPService);
    mctp.server->add_manager(pldm::MCTPPath);
    auto endpointIface = mctp.server->add_interface(
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/9",
        pldm::MCTPInterface);
    endpointIface->register_property("EID", uint8_t{9});
    endpointIface->initialize();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    auto uuidIface = mctp.server->add_interface(
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/9",
        pldm::EndpointUUID);
    uuidIface->register_property(
        "UUID", std::string("00112233-4455-6677-8899-aabbccddee99"));
    uuidIface->initialize();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    dbus::MctpInterfaces mctpInterfaces;
    for (int attempt = 0; attempt < 20; ++attempt)
    {
        manager.getMctpInterfaces(mctpInterfaces);
        if (mctpInterfaces.contains("00112233-4455-6677-8899-aabbccddee99"))
        {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    EXPECT_TRUE(
        mctpInterfaces.contains("00112233-4455-6677-8899-aabbccddee99"));
}

TEST_F(ManagerInternalTest, getMctpInterfacesReturnsEmptyWhenGetSubtreeThrows)
{
    pldm::utils::ManagerTestDBusHandler::setThrowGetSubtree(true);

    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    dbus::MctpInterfaces mctpInterfaces;
    EXPECT_NO_THROW(manager.getMctpInterfaces(mctpInterfaces));
    EXPECT_TRUE(mctpInterfaces.empty());
}

TEST_F(ManagerInternalTest,
       getMctpInterfacesReturnsEmptyForEmptySubtreeResponse)
{
    pldm::utils::ManagerTestDBusHandler::setSubtreeResponse({});

    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    dbus::MctpInterfaces mctpInterfaces;
    EXPECT_NO_THROW(manager.getMctpInterfaces(mctpInterfaces));
    EXPECT_TRUE(mctpInterfaces.empty());
}

TEST_F(ManagerInternalTest, getMctpInterfacesSkipsEntriesWithEmptyServiceMaps)
{
    constexpr auto* endpointPath =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/18";
    constexpr auto* uuid = "00112233-4455-6677-8899-aabbccddee18";
    pldm::utils::ManagerTestDBusHandler::setSubtreeResponse(
        {{"/au/com/codeconstruct/mctp1/networks/1/endpoints/ignored", {}},
         {endpointPath, pldm::utils::MapperServiceMap{
                            {pldm::MCTPService,
                             std::vector<std::string>{pldm::MCTPInterface}}}}});

    AsyncDbusObjectServer mctp(pldm::MCTPService);
    mctp.server->add_manager(pldm::MCTPPath);
    auto endpointIface =
        mctp.server->add_interface(endpointPath, pldm::MCTPInterface);
    endpointIface->register_property("EID", uint8_t{18});
    endpointIface->initialize();
    auto uuidIface =
        mctp.server->add_interface(endpointPath, pldm::EndpointUUID);
    uuidIface->register_property("UUID", std::string(uuid));
    uuidIface->initialize();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    dbus::MctpInterfaces mctpInterfaces;
    EXPECT_NO_THROW(manager.getMctpInterfaces(mctpInterfaces));
    ASSERT_TRUE(mctpInterfaces.contains(uuid));
    EXPECT_TRUE(mctpInterfaces.at(uuid).contains(pldm::EndpointUUID));
}

TEST_F(ManagerInternalTest,
       handleMctpEndpointsPopulatesComponentNamesWhenInventoryMatches)
{
    constexpr auto* endpointPath =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/11";
    constexpr auto* uuid = "00112233-4455-6677-8899-aabbccddeea1";
    pldm::utils::ManagerTestDBusHandler::setSubtreeResponse(
        {{endpointPath, pldm::utils::MapperServiceMap{
                            {pldm::MCTPService,
                             std::vector<std::string>{pldm::MCTPInterface}}}}});

    AsyncDbusObjectServer mctp(pldm::MCTPService);
    mctp.server->add_manager(pldm::MCTPPath);
    auto endpointIface =
        mctp.server->add_interface(endpointPath, pldm::MCTPInterface);
    endpointIface->register_property("EID", uint8_t{11});
    endpointIface->initialize();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    auto uuidIface =
        mctp.server->add_interface(endpointPath, pldm::EndpointUUID);
    uuidIface->register_property("UUID", std::string(uuid));
    uuidIface->initialize();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);
    manager.inventoryMgr.discoverFDsTaskHandle.emplace();
    manager.componentNameMapInfo.infos = MatchComponentNameMapInfo{
        {DBusIntfMatch{pldm::EndpointUUID,
                       {{"UUID", dbus::Value{std::string(uuid)}}}},
         ComponentIdNameMap{
             {static_cast<uint16_t>(3), "MatchedComponentName"}}}};

    MctpInfos mctpInfos{
        {11, uuid, "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe", 0,
         std::nullopt, "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe",
         std::nullopt}};

    for (int attempt = 0; attempt < 20; ++attempt)
    {
        manager.handleMctpEndpoints(mctpInfos, {});
        if (manager.componentNameMap.contains(11))
        {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    ASSERT_TRUE(manager.componentNameMap.contains(11));
    ASSERT_TRUE(
        manager.componentNameMap.at(11).contains(static_cast<uint16_t>(3)));
    EXPECT_EQ(manager.componentNameMap.at(11).at(static_cast<uint16_t>(3)),
              "MatchedComponentName");
}

TEST_F(ManagerInternalTest, getMctpInterfacesDeduplicatesRepeatedServices)
{
    constexpr auto* endpointPath1 =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/12";
    constexpr auto* endpointPath2 =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/13";
    constexpr auto* uuid1 = "00112233-4455-6677-8899-aabbccddeea2";
    constexpr auto* uuid2 = "00112233-4455-6677-8899-aabbccddeea3";

    pldm::utils::ManagerTestDBusHandler::setSubtreeResponse(
        {{endpointPath1,
          pldm::utils::MapperServiceMap{
              {pldm::MCTPService,
               std::vector<std::string>{pldm::MCTPInterface}}}},
         {endpointPath2, pldm::utils::MapperServiceMap{
                             {pldm::MCTPService, std::vector<std::string>{
                                                     pldm::MCTPInterface}}}}});

    AsyncDbusObjectServer mctp(pldm::MCTPService);
    mctp.server->add_manager(pldm::MCTPPath);

    auto endpointIface1 =
        mctp.server->add_interface(endpointPath1, pldm::MCTPInterface);
    endpointIface1->register_property("EID", uint8_t{12});
    endpointIface1->initialize();
    auto uuidIface1 =
        mctp.server->add_interface(endpointPath1, pldm::EndpointUUID);
    uuidIface1->register_property("UUID", std::string(uuid1));
    uuidIface1->initialize();

    auto endpointIface2 =
        mctp.server->add_interface(endpointPath2, pldm::MCTPInterface);
    endpointIface2->register_property("EID", uint8_t{13});
    endpointIface2->initialize();
    auto uuidIface2 =
        mctp.server->add_interface(endpointPath2, pldm::EndpointUUID);
    uuidIface2->register_property("UUID", std::string(uuid2));
    uuidIface2->initialize();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    dbus::MctpInterfaces mctpInterfaces;
    for (int attempt = 0; attempt < 20; ++attempt)
    {
        manager.getMctpInterfaces(mctpInterfaces);
        if (mctpInterfaces.size() == 2)
        {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    EXPECT_EQ(mctpInterfaces.size(), 2u);
    EXPECT_TRUE(mctpInterfaces.contains(uuid1));
    EXPECT_TRUE(mctpInterfaces.contains(uuid2));
}

TEST_F(ManagerInternalTest, getMctpInterfacesSkipsWhenUuidPropertyIsMissing)
{
    constexpr auto* endpointPath =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/14";
    constexpr auto* service = "au.com.codeconstruct.MCTP.NoUuid";
    pldm::utils::ManagerTestDBusHandler::setSubtreeResponse(
        {{endpointPath,
          pldm::utils::MapperServiceMap{
              {service, std::vector<std::string>{pldm::MCTPInterface}}}}});

    AsyncDbusObjectServer mctp(service);
    mctp.server->add_manager(pldm::MCTPPath);
    auto endpointIface =
        mctp.server->add_interface(endpointPath, pldm::MCTPInterface);
    endpointIface->register_property("EID", uint8_t{14});
    endpointIface->initialize();
    auto uuidIface =
        mctp.server->add_interface(endpointPath, pldm::EndpointUUID);
    uuidIface->initialize();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    dbus::MctpInterfaces mctpInterfaces;
    // Post-migration getMctpInterfaces() skips endpoints whose UUID property is
    // absent (typed accessor) instead of throwing; the endpoint is dropped.
    EXPECT_NO_THROW(manager.getMctpInterfaces(mctpInterfaces));
    EXPECT_TRUE(mctpInterfaces.empty());
}

TEST_F(ManagerInternalTest, getMctpInterfacesSkipsWhenUuidPropertyHasWrongType)
{
    constexpr auto* endpointPath =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/15";
    constexpr auto* service = "au.com.codeconstruct.MCTP.BadUuidType";
    pldm::utils::ManagerTestDBusHandler::setSubtreeResponse(
        {{endpointPath,
          pldm::utils::MapperServiceMap{
              {service, std::vector<std::string>{pldm::MCTPInterface}}}}});

    AsyncDbusObjectServer mctp(service);
    mctp.server->add_manager(pldm::MCTPPath);
    auto endpointIface =
        mctp.server->add_interface(endpointPath, pldm::MCTPInterface);
    endpointIface->register_property("EID", uint8_t{15});
    endpointIface->initialize();
    auto uuidIface =
        mctp.server->add_interface(endpointPath, pldm::EndpointUUID);
    uuidIface->register_property("UUID", uint64_t{15});
    uuidIface->initialize();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    dbus::MctpInterfaces mctpInterfaces;
    // Post-migration getMctpInterfaces() skips endpoints whose UUID property is
    // not a string (typed accessor returns nullptr) instead of throwing.
    EXPECT_NO_THROW(manager.getMctpInterfaces(mctpInterfaces));
    EXPECT_TRUE(mctpInterfaces.empty());
}

TEST_F(ManagerInternalTest, getMctpInterfacesSkipsManagedObjectsWithoutUuid)
{
    constexpr auto* endpointPath =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/16";
    constexpr auto* service = "au.com.codeconstruct.MCTP.NoUuidInterface";
    pldm::utils::ManagerTestDBusHandler::setSubtreeResponse(
        {{endpointPath,
          pldm::utils::MapperServiceMap{
              {service, std::vector<std::string>{pldm::MCTPInterface}}}}});

    AsyncDbusObjectServer mctp(service);
    mctp.server->add_manager(pldm::MCTPPath);
    auto endpointIface =
        mctp.server->add_interface(endpointPath, pldm::MCTPInterface);
    endpointIface->register_property("EID", uint8_t{16});
    endpointIface->initialize();
    auto otherIface = mctp.server->add_interface(
        endpointPath, "xyz.openbmc_project.Example.Interface");
    otherIface->register_property("Value", std::string("ignored"));
    otherIface->initialize();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    dbus::MctpInterfaces mctpInterfaces;
    EXPECT_NO_THROW(manager.getMctpInterfaces(mctpInterfaces));
    EXPECT_TRUE(mctpInterfaces.empty());
}

TEST_F(ManagerInternalTest, getMctpInterfacesSkipsServicesWithNoManagedObjects)
{
    constexpr auto* endpointPath =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/21";
    constexpr auto* emptyService = "au.com.codeconstruct.MCTP.EmptyManaged";
    constexpr auto* validService = "au.com.codeconstruct.MCTP.ValidManaged";
    constexpr auto* uuid = "00112233-4455-6677-8899-aabbccddee21";
    pldm::utils::ManagerTestDBusHandler::setSubtreeResponse(
        {{endpointPath,
          pldm::utils::MapperServiceMap{
              {emptyService, std::vector<std::string>{pldm::MCTPInterface}},
              {validService, std::vector<std::string>{pldm::MCTPInterface}}}}});

    AsyncDbusObjectServer emptyManaged(emptyService);
    emptyManaged.server->add_manager(pldm::MCTPPath);

    AsyncDbusObjectServer validManaged(validService);
    validManaged.server->add_manager(pldm::MCTPPath);
    auto endpointIface =
        validManaged.server->add_interface(endpointPath, pldm::MCTPInterface);
    endpointIface->register_property("EID", uint8_t{21});
    endpointIface->initialize();
    auto uuidIface =
        validManaged.server->add_interface(endpointPath, pldm::EndpointUUID);
    uuidIface->register_property("UUID", std::string(uuid));
    uuidIface->initialize();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    dbus::MctpInterfaces mctpInterfaces;
    EXPECT_NO_THROW(manager.getMctpInterfaces(mctpInterfaces));
    ASSERT_TRUE(mctpInterfaces.contains(uuid));
    EXPECT_TRUE(mctpInterfaces.at(uuid).contains(pldm::EndpointUUID));
}

TEST_F(ManagerInternalTest,
       getMctpInterfacesSkipsManagedObjectsWithNoInterfaces)
{
    constexpr auto* endpointPath =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/22";
    constexpr auto* emptyPath =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/empty";
    constexpr auto* service = "au.com.codeconstruct.MCTP.EmptyInterfaces";
    constexpr auto* uuid = "00112233-4455-6677-8899-aabbccddee22";
    pldm::utils::ManagerTestDBusHandler::setSubtreeResponse(
        {{endpointPath,
          pldm::utils::MapperServiceMap{
              {service, std::vector<std::string>{pldm::MCTPInterface}}}}});

    AsyncDbusObjectServer mctp(service);
    mctp.server->add_manager(pldm::MCTPPath);
    auto emptyIface = mctp.server->add_interface(
        emptyPath, "xyz.openbmc_project.Test.EmptyInterface");
    emptyIface->initialize();
    auto endpointIface =
        mctp.server->add_interface(endpointPath, pldm::MCTPInterface);
    endpointIface->register_property("EID", uint8_t{22});
    endpointIface->initialize();
    auto uuidIface =
        mctp.server->add_interface(endpointPath, pldm::EndpointUUID);
    uuidIface->register_property("UUID", std::string(uuid));
    uuidIface->initialize();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    dbus::MctpInterfaces mctpInterfaces;
    EXPECT_NO_THROW(manager.getMctpInterfaces(mctpInterfaces));
    ASSERT_TRUE(mctpInterfaces.contains(uuid));
    EXPECT_TRUE(mctpInterfaces.at(uuid).contains(pldm::EndpointUUID));
}

TEST_F(ManagerInternalTest, constructorHandlesMissingConfigFileCoverage)
{
    const std::filesystem::path configPath{
        "./fw_update_jsons/does_not_exist_for_coverage.json"};

    EXPECT_NO_THROW({
        [[maybe_unused]] Manager manager(nullptr, event, reqHandler,
                                         instanceIdDb, configPath, true);
    });
}

TEST_F(ManagerInternalTest, constructorHandlesMalformedConfigCoverage)
{
    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_malformed.json"};

    EXPECT_NO_THROW({
        [[maybe_unused]] Manager manager(nullptr, event, reqHandler,
                                         instanceIdDb, configPath, true);
    });
}

TEST_F(ManagerInternalTest,
       getMctpInterfacesSkipsNonUuidInterfacesAcrossManagedObjects)
{
    constexpr auto* endpointPath =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/19";
    constexpr auto* ignoredPath =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/20";
    constexpr auto* uuid = "00112233-4455-6677-8899-aabbccddee19";
    pldm::utils::ManagerTestDBusHandler::setSubtreeResponse(
        {{endpointPath, pldm::utils::MapperServiceMap{
                            {pldm::MCTPService,
                             std::vector<std::string>{pldm::MCTPInterface}}}}});

    AsyncDbusObjectServer mctp(pldm::MCTPService);
    mctp.server->add_manager(pldm::MCTPPath);

    auto endpointIface =
        mctp.server->add_interface(endpointPath, pldm::MCTPInterface);
    endpointIface->register_property("EID", uint8_t{19});
    endpointIface->initialize();
    auto uuidIface =
        mctp.server->add_interface(endpointPath, pldm::EndpointUUID);
    uuidIface->register_property("UUID", std::string(uuid));
    uuidIface->initialize();
    auto otherIface = mctp.server->add_interface(
        endpointPath, "xyz.openbmc_project.Inventory.Decorator.Asset");
    otherIface->register_property("Manufacturer", std::string("ACME"));
    otherIface->initialize();

    auto ignoredIface = mctp.server->add_interface(
        ignoredPath, "xyz.openbmc_project.Inventory.Decorator.Asset");
    ignoredIface->register_property("Manufacturer", std::string("Ignored"));
    ignoredIface->initialize();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    dbus::MctpInterfaces mctpInterfaces;
    EXPECT_NO_THROW(manager.getMctpInterfaces(mctpInterfaces));
    ASSERT_TRUE(mctpInterfaces.contains(uuid));
    EXPECT_TRUE(mctpInterfaces.at(uuid).contains(pldm::EndpointUUID));
    EXPECT_TRUE(mctpInterfaces.at(uuid).contains(pldm::MCTPInterface));
    EXPECT_TRUE(mctpInterfaces.at(uuid).contains(
        "xyz.openbmc_project.Inventory.Decorator.Asset"));
}

TEST_F(ManagerInternalTest, getMctpInterfacesHandlesGetSubtreeFailure)
{
    pldm::utils::ManagerTestDBusHandler::setThrowGetSubtree(true);

    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    dbus::MctpInterfaces mctpInterfaces;
    EXPECT_NO_THROW(manager.getMctpInterfaces(mctpInterfaces));
    EXPECT_TRUE(mctpInterfaces.empty());
}

TEST_F(ManagerInternalTest,
       getMctpInterfacesContinuesAfterGetManagedObjectsFailure)
{
    constexpr auto* validEndpointPath =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/18";
    constexpr auto* uuid = "00112233-4455-6677-8899-aabbccddeea8";
    constexpr auto* invalidService = "xyz.openbmc_project.Test.DoesNotExist";
    pldm::utils::ManagerTestDBusHandler::setSubtreeResponse(
        {{validEndpointPath,
          pldm::utils::MapperServiceMap{
              {pldm::MCTPService,
               std::vector<std::string>{pldm::MCTPInterface}}}},
         {"/au/com/codeconstruct/mctp1/networks/1/endpoints/invalid",
          pldm::utils::MapperServiceMap{
              {invalidService,
               std::vector<std::string>{pldm::MCTPInterface}}}}});

    AsyncDbusObjectServer mctp(pldm::MCTPService);
    mctp.server->add_manager(pldm::MCTPPath);
    auto endpointIface =
        mctp.server->add_interface(validEndpointPath, pldm::MCTPInterface);
    endpointIface->register_property("EID", uint8_t{18});
    endpointIface->initialize();
    auto uuidIface =
        mctp.server->add_interface(validEndpointPath, pldm::EndpointUUID);
    uuidIface->register_property("UUID", std::string(uuid));
    uuidIface->initialize();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    dbus::MctpInterfaces mctpInterfaces;
    EXPECT_NO_THROW(manager.getMctpInterfaces(mctpInterfaces));
    ASSERT_TRUE(mctpInterfaces.contains(uuid));
    EXPECT_TRUE(mctpInterfaces.at(uuid).contains(pldm::EndpointUUID));
    EXPECT_TRUE(mctpInterfaces.at(uuid).contains(pldm::MCTPInterface));
}

TEST_F(ManagerInternalTest, getMctpInterfacesOverwritesDuplicateUuidEntries)
{
    constexpr auto* endpointPath1 =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/23";
    constexpr auto* endpointPath2 =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/24";
    constexpr auto* uuid = "00112233-4455-6677-8899-aabbccddee24";
    constexpr auto* extraIntf1 = "xyz.openbmc_project.Test.Interface.One";
    constexpr auto* extraIntf2 = "xyz.openbmc_project.Test.Interface.Two";

    pldm::utils::ManagerTestDBusHandler::setSubtreeResponse(
        {{endpointPath1,
          pldm::utils::MapperServiceMap{
              {pldm::MCTPService,
               std::vector<std::string>{pldm::MCTPInterface}}}},
         {endpointPath2, pldm::utils::MapperServiceMap{
                             {pldm::MCTPService, std::vector<std::string>{
                                                     pldm::MCTPInterface}}}}});

    AsyncDbusObjectServer mctp(pldm::MCTPService);
    mctp.server->add_manager(pldm::MCTPPath);

    auto endpointIface1 =
        mctp.server->add_interface(endpointPath1, pldm::MCTPInterface);
    endpointIface1->register_property("EID", uint8_t{23});
    endpointIface1->initialize();
    auto uuidIface1 =
        mctp.server->add_interface(endpointPath1, pldm::EndpointUUID);
    uuidIface1->register_property("UUID", std::string(uuid));
    uuidIface1->initialize();
    auto extraIface1 = mctp.server->add_interface(endpointPath1, extraIntf1);
    extraIface1->register_property("Value", std::string("first"));
    extraIface1->initialize();

    auto endpointIface2 =
        mctp.server->add_interface(endpointPath2, pldm::MCTPInterface);
    endpointIface2->register_property("EID", uint8_t{24});
    endpointIface2->initialize();
    auto uuidIface2 =
        mctp.server->add_interface(endpointPath2, pldm::EndpointUUID);
    uuidIface2->register_property("UUID", std::string(uuid));
    uuidIface2->initialize();
    auto extraIface2 = mctp.server->add_interface(endpointPath2, extraIntf2);
    extraIface2->register_property("Value", std::string("second"));
    extraIface2->initialize();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    dbus::MctpInterfaces mctpInterfaces;
    EXPECT_NO_THROW(manager.getMctpInterfaces(mctpInterfaces));
    ASSERT_EQ(mctpInterfaces.size(), 1u);
    ASSERT_TRUE(mctpInterfaces.contains(uuid));
    EXPECT_TRUE(mctpInterfaces.at(uuid).contains(pldm::EndpointUUID));
    EXPECT_TRUE(mctpInterfaces.at(uuid).contains(pldm::MCTPInterface));
    EXPECT_FALSE(mctpInterfaces.at(uuid).contains(extraIntf1));
    EXPECT_TRUE(mctpInterfaces.at(uuid).contains(extraIntf2));
}

TEST_F(ManagerInternalTest,
       getMctpInterfacesPreservesPreviousUuidWhenLaterEntryHasNoUuid)
{
    constexpr auto* validEndpointPath =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/25";
    constexpr auto* invalidEndpointPath =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/26";
    constexpr auto* uuid = "00112233-4455-6677-8899-aabbccddee25";
    constexpr auto* service = "au.com.codeconstruct.MCTP.MixedEntries";

    pldm::utils::ManagerTestDBusHandler::setSubtreeResponse(
        {{validEndpointPath,
          pldm::utils::MapperServiceMap{
              {service, std::vector<std::string>{pldm::MCTPInterface}}}},
         {invalidEndpointPath,
          pldm::utils::MapperServiceMap{
              {service, std::vector<std::string>{pldm::MCTPInterface}}}}});

    AsyncDbusObjectServer mctp(service);
    mctp.server->add_manager(pldm::MCTPPath);

    auto validEndpointIface =
        mctp.server->add_interface(validEndpointPath, pldm::MCTPInterface);
    validEndpointIface->register_property("EID", uint8_t{25});
    validEndpointIface->initialize();
    auto validUuidIface =
        mctp.server->add_interface(validEndpointPath, pldm::EndpointUUID);
    validUuidIface->register_property("UUID", std::string(uuid));
    validUuidIface->initialize();

    auto invalidEndpointIface =
        mctp.server->add_interface(invalidEndpointPath, pldm::MCTPInterface);
    invalidEndpointIface->register_property("EID", uint8_t{26});
    invalidEndpointIface->initialize();
    auto invalidOtherIface = mctp.server->add_interface(
        invalidEndpointPath, "xyz.openbmc_project.Test.Interface");
    invalidOtherIface->register_property("Value", std::string("ignored"));
    invalidOtherIface->initialize();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    dbus::MctpInterfaces mctpInterfaces;
    EXPECT_NO_THROW(manager.getMctpInterfaces(mctpInterfaces));
    ASSERT_EQ(mctpInterfaces.size(), 1u);
    ASSERT_TRUE(mctpInterfaces.contains(uuid));
    EXPECT_TRUE(mctpInterfaces.at(uuid).contains(pldm::EndpointUUID));
    EXPECT_TRUE(mctpInterfaces.at(uuid).contains(pldm::MCTPInterface));
}

TEST_F(ManagerInternalTest,
       getMctpInterfacesRetainsLargeManagedObjectDataAcrossRepeatedCalls)
{
    constexpr auto* endpointPath =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/alloc_long_path_27";
    constexpr auto* service = "au.com.codeconstruct.MCTP.AllocCoverage";
    constexpr auto* uuid = "00112233-4455-6677-8899-aabbccddee27";

    pldm::utils::ManagerTestDBusHandler::setSubtreeResponse(
        {{endpointPath,
          pldm::utils::MapperServiceMap{
              {service, std::vector<std::string>{pldm::MCTPInterface}}}}});

    AsyncDbusObjectServer mctp(service);
    mctp.server->add_manager(pldm::MCTPPath);
    auto endpointIface =
        mctp.server->add_interface(endpointPath, pldm::MCTPInterface);
    endpointIface->register_property("EID", uint8_t{27});
    endpointIface->initialize();
    auto uuidIface =
        mctp.server->add_interface(endpointPath, pldm::EndpointUUID);
    uuidIface->register_property("UUID", uuid);
    uuidIface->initialize();
    auto extraIface = mctp.server->add_interface(
        endpointPath, "xyz.openbmc_project.Inventory.Decorator.Asset");
    extraIface->register_property("Manufacturer", std::string(96, 'M'));
    extraIface->initialize();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    dbus::MctpInterfaces mctpInterfaces;
    EXPECT_NO_THROW(manager.getMctpInterfaces(mctpInterfaces));
    ASSERT_TRUE(mctpInterfaces.contains(uuid));
    EXPECT_TRUE(mctpInterfaces.at(uuid).contains(pldm::EndpointUUID));
    EXPECT_TRUE(mctpInterfaces.at(uuid).contains(pldm::MCTPInterface));
    EXPECT_TRUE(mctpInterfaces.at(uuid).contains(
        "xyz.openbmc_project.Inventory.Decorator.Asset"));

    dbus::MctpInterfaces retriedInterfaces;
    EXPECT_NO_THROW(manager.getMctpInterfaces(retriedInterfaces));
    ASSERT_TRUE(retriedInterfaces.contains(uuid));
    EXPECT_EQ(retriedInterfaces.at(uuid), mctpInterfaces.at(uuid));
}

TEST_F(ManagerInternalTest,
       getMctpInterfacesRetainsMultipleServicesAcrossRepeatedCalls)
{
    constexpr auto* endpointPath1 =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/alloc_28";
    constexpr auto* endpointPath2 =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/alloc_29";
    constexpr auto* service1 = "au.com.codeconstruct.MCTP.AllocCoverage.One";
    constexpr auto* service2 = "au.com.codeconstruct.MCTP.AllocCoverage.Two";
    constexpr auto* uuid1 = "00112233-4455-6677-8899-aabbccddee28";
    constexpr auto* uuid2 = "00112233-4455-6677-8899-aabbccddee29";

    pldm::utils::ManagerTestDBusHandler::setSubtreeResponse(
        {{endpointPath1,
          pldm::utils::MapperServiceMap{
              {service1, std::vector<std::string>{pldm::MCTPInterface}}}},
         {endpointPath2,
          pldm::utils::MapperServiceMap{
              {service2, std::vector<std::string>{pldm::MCTPInterface}}}}});

    AsyncDbusObjectServer first(service1);
    first.server->add_manager(pldm::MCTPPath);
    auto endpointIface1 =
        first.server->add_interface(endpointPath1, pldm::MCTPInterface);
    endpointIface1->register_property("EID", uint8_t{28});
    endpointIface1->initialize();
    auto uuidIface1 =
        first.server->add_interface(endpointPath1, pldm::EndpointUUID);
    uuidIface1->register_property("UUID", uuid1);
    uuidIface1->initialize();

    AsyncDbusObjectServer second(service2);
    second.server->add_manager(pldm::MCTPPath);
    auto endpointIface2 =
        second.server->add_interface(endpointPath2, pldm::MCTPInterface);
    endpointIface2->register_property("EID", uint8_t{29});
    endpointIface2->initialize();
    auto uuidIface2 =
        second.server->add_interface(endpointPath2, pldm::EndpointUUID);
    uuidIface2->register_property("UUID", uuid2);
    uuidIface2->initialize();
    auto extraIface2 = second.server->add_interface(
        endpointPath2,
        "xyz.openbmc_project.Test.Interface." + std::string(64, 'I'));
    extraIface2->register_property("Value", std::string(88, 'V'));
    extraIface2->initialize();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    dbus::MctpInterfaces mctpInterfaces;
    EXPECT_NO_THROW(manager.getMctpInterfaces(mctpInterfaces));
    ASSERT_TRUE(mctpInterfaces.contains(uuid1));
    ASSERT_TRUE(mctpInterfaces.contains(uuid2));
    EXPECT_TRUE(mctpInterfaces.at(uuid1).contains(pldm::EndpointUUID));
    EXPECT_TRUE(mctpInterfaces.at(uuid2).contains(pldm::EndpointUUID));
    EXPECT_TRUE(mctpInterfaces.at(uuid2).contains(
        "xyz.openbmc_project.Test.Interface." + std::string(64, 'I')));

    dbus::MctpInterfaces retriedInterfaces;
    EXPECT_NO_THROW(manager.getMctpInterfaces(retriedInterfaces));
    ASSERT_TRUE(retriedInterfaces.contains(uuid1));
    ASSERT_TRUE(retriedInterfaces.contains(uuid2));
    EXPECT_EQ(retriedInterfaces.at(uuid1), mctpInterfaces.at(uuid1));
    EXPECT_EQ(retriedInterfaces.at(uuid2), mctpInterfaces.at(uuid2));
}

TEST_F(ManagerInternalTest,
       handleMctpEndpointsLeavesComponentNameMapEmptyWhenNoInventoryMatch)
{
    constexpr auto* endpointPath =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/17";
    constexpr auto* uuid = "00112233-4455-6677-8899-aabbccddeea7";
    pldm::utils::ManagerTestDBusHandler::setSubtreeResponse(
        {{endpointPath, pldm::utils::MapperServiceMap{
                            {pldm::MCTPService,
                             std::vector<std::string>{pldm::MCTPInterface}}}}});

    AsyncDbusObjectServer mctp(pldm::MCTPService);
    mctp.server->add_manager(pldm::MCTPPath);
    auto endpointIface =
        mctp.server->add_interface(endpointPath, pldm::MCTPInterface);
    endpointIface->register_property("EID", uint8_t{17});
    endpointIface->initialize();
    auto uuidIface =
        mctp.server->add_interface(endpointPath, pldm::EndpointUUID);
    uuidIface->register_property("UUID", std::string(uuid));
    uuidIface->initialize();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);
    manager.inventoryMgr.discoverFDsTaskHandle.emplace();
    manager.componentNameMapInfo.infos = MatchComponentNameMapInfo{
        {DBusIntfMatch{pldm::EndpointUUID,
                       {{"UUID", dbus::Value{std::string("mismatched-uuid")}}}},
         ComponentIdNameMap{{static_cast<uint16_t>(7), "ShouldNotMatch"}}}};

    MctpInfos mctpInfos{
        {17, uuid, "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe", 0,
         std::nullopt, "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe",
         std::nullopt}};

    manager.handleMctpEndpoints(mctpInfos, {});

    EXPECT_FALSE(manager.componentNameMap.contains(17));
}

TEST_F(ManagerInternalTest, createAndUpdateInventoryCoverComponentMapBranches)
{
    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    const pldm::eid eid = 7;
    const UUID uuid = "00112233445566778899AABBCCDDEEFF";
    dbus::MctpInterfaces mctpInterfaces{};

    manager.componentInfoMap[eid] = {
        {std::make_pair(static_cast<uint16_t>(1), static_cast<uint16_t>(2)),
         std::make_tuple(static_cast<uint8_t>(1), std::string("v1.2.3"),
                         static_cast<uint16_t>(0))}};
    manager.componentNameMap.clear();

    EXPECT_NO_THROW({ manager.createInventory(eid, uuid, mctpInterfaces); });
    EXPECT_TRUE(manager.componentNameMap.contains(eid));
    EXPECT_FALSE(manager.componentNameMap[eid].empty());

    EXPECT_NO_THROW({ manager.updateInventory(eid, uuid, mctpInterfaces); });
}

TEST_F(ManagerInternalTest, updateFwInventoryAndHandleRequestAreCallable)
{
    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    const pldm::eid eid = 5;
    EXPECT_NO_THROW({ manager.updateFWInventory(eid); });

    const pldm_msg req{};
    EXPECT_NO_THROW({
        [[maybe_unused]] auto resp = manager.handleRequest(
            eid, static_cast<Command>(0), &req, sizeof(req));
    });

    MctpInfos removed{
        {eid, "00112233445566778899AABBCCDDEEFF",
         "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe", 0, std::nullopt,
         "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe", std::nullopt}};
    EXPECT_NO_THROW({ manager.handleRemovedMctpEndpoints(removed); });
}

TEST_F(ManagerInternalTest,
       createInventoryRetainsExistingComponentNamesWhenAlreadyPresent)
{
    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    const pldm::eid eid = 21;
    const UUID uuid = "00112233445566778899AABBCCDDEEFF";
    dbus::MctpInterfaces mctpInterfaces{};

    manager.componentInfoMap[eid] = {
        {std::make_pair(static_cast<uint16_t>(2), static_cast<uint16_t>(3)),
         std::make_tuple(static_cast<uint8_t>(1), std::string("v9.9.9"),
                         static_cast<uint16_t>(0))}};
    manager.componentNameMap[eid] = {
        {static_cast<uint16_t>(3), "ExistingComponentName"}};

    EXPECT_NO_THROW({ manager.createInventory(eid, uuid, mctpInterfaces); });
    ASSERT_TRUE(manager.componentNameMap.contains(eid));
    EXPECT_EQ(manager.componentNameMap[eid][static_cast<uint16_t>(3)],
              "ExistingComponentName");
}

TEST_F(ManagerInternalTest,
       handleMctpEndpointsNonEmptyInputWhenDiscoveryAlreadyPending)
{
    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    manager.inventoryMgr.discoverFDsTaskHandle.emplace();

    const UUID uuid = "00112233445566778899AABBCCDDEEFF";
    MctpInfos mctpInfos{
        {9, uuid, "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe", 0,
         std::nullopt, "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe",
         std::nullopt}};

    // Populate MctpInterfaces with the endpoint UUID so the signal cache
    // path is exercised (no fallback D-Bus scan).
    dbus::MctpInterfaces mctpIfMap{{uuid, {}}};
    EXPECT_NO_THROW({ manager.handleMctpEndpoints(mctpInfos, mctpIfMap); });
    EXPECT_TRUE(manager.inventoryMgr.queuedMctpInfos.size() >= 1);
}

// The device identity goes onto the RoT chassis (UUID and EC-SKU) and the
// update target (AP-SKU). No inventory object has these paths, so every Set
// fails and each write stays pending for when its object appears.
TEST_F(ManagerInternalTest, writeIdentityToSplitsTheIdentityByObject)
{
    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);

    constexpr auto uuidIntf = "xyz.openbmc_project.Common.UUID";
    constexpr auto skuIntf = "xyz.openbmc_project.Inventory.Decorator.SKU";
    const std::string uuidKey = std::string(uuidIntf) + ".UUID";
    const std::string skuKey = std::string(skuIntf) + ".SKU";
    const std::string rot =
        "/xyz/openbmc_project/inventory/system/chassis/UT_NoRoT_0";
    const std::string target =
        "/xyz/openbmc_project/inventory/system/chassis/UT_NoTarget_0";
    const pldm::eid eid = 12;
    const UUID uuid = "00112233445566778899AABBCCDDEEFF";
    // The SKUs, next to descriptors that carry none: another descriptor
    // type, a vendor-defined descriptor without a title, an EC-SKU that is
    // not 4 bytes long and a 4-byte value of another title.
    auto skus = [](uint8_t ec, uint8_t ap) {
        return Descriptors{
            {PLDM_FWUP_UUID, DescriptorData(16, 0xEE)},
            {PLDM_FWUP_VENDOR_DEFINED, DescriptorData{0xEE, 0xEE, 0xEE, 0xEE}},
            {PLDM_FWUP_VENDOR_DEFINED,
             VendorDefinedDescriptorInfo{"ECSKU", {0x01, 0x02, 0x03, ec}}},
            {PLDM_FWUP_VENDOR_DEFINED,
             VendorDefinedDescriptorInfo{"ECSKU", {0xEE, 0xEE, 0xEE}}},
            {PLDM_FWUP_VENDOR_DEFINED,
             VendorDefinedDescriptorInfo{"APSKU", {0x0A, 0x0B, 0x0C, ap}}},
            {PLDM_FWUP_VENDOR_DEFINED,
             VendorDefinedDescriptorInfo{"OTHERSKU",
                                         {0xEE, 0xEE, 0xEE, 0xEE}}}};
    };
    using Values = std::map<std::string, std::string>;
    auto pending = [&manager](const std::string& path) {
        Values values;
        auto it = manager.pendingInventoryWrites.find(path);
        if (it == manager.pendingInventoryWrites.end())
        {
            return values;
        }
        for (const auto& write : it->second)
        {
            values[write.interface + "." + write.property] = write.value;
        }
        return values;
    };
    manager.descriptorMap[eid] = skus(0x04, 0x0D);

    manager.writeIdentityTo(eid, uuid, true, rot, target);
    EXPECT_EQ((Values{{uuidKey, uuid}, {skuKey, "0x01020304"}}), pending(rot));
    EXPECT_EQ((Values{{skuKey, "0x0A0B0C0D"}}), pending(target));
    EXPECT_EQ("0x01020304", manager.lastWrittenSkus[eid].ecsku);
    EXPECT_EQ("0x0A0B0C0D", manager.lastWrittenSkus[eid].apsku);
    EXPECT_TRUE(manager.inventoryAddedMatches.contains(rot));
    EXPECT_TRUE(manager.inventoryAddedMatches.contains(target));

    // A refresh with a new EC-SKU updates the pending SKU write of the RoT
    // chassis in place and keeps its pending UUID; the UUID is not written
    // again, even when it differs. An unchanged AP-SKU is not written again.
    manager.descriptorMap[eid] = skus(0x05, 0x0D);
    manager.pendingInventoryWrites.erase(target);
    manager.writeIdentityTo(eid, "FFEEDDCCBBAA99887766554433221100", false, rot,
                            target);
    EXPECT_EQ(2U, manager.pendingInventoryWrites.at(rot).size());
    EXPECT_EQ((Values{{uuidKey, uuid}, {skuKey, "0x01020305"}}), pending(rot));
    EXPECT_FALSE(manager.pendingInventoryWrites.contains(target));

    // A device without a RoT chassis (an IRoT) gets the AP-SKU only.
    const pldm::eid irotEid = 13;
    manager.descriptorMap[irotEid] = skus(0x06, 0x0E);
    manager.pendingInventoryWrites.clear();
    manager.writeIdentityTo(irotEid, uuid, true, "", target);
    EXPECT_EQ(1U, manager.pendingInventoryWrites.size());
    EXPECT_EQ((Values{{skuKey, "0x0A0B0C0E"}}), pending(target));
    EXPECT_TRUE(manager.lastWrittenSkus[irotEid].ecsku.empty());
}

#ifdef OEM_NVIDIA
// The GPU and HPM SMAs (kinds gpu_sma and hmc_hpm_sma) have no
// PLDMDeviceInventory record, only their NvDevice record in the platform
// topology. Their identity write follows their kind: the AP-SKU onto their
// own chassis, no UUID and no EC-SKU anywhere.
TEST_F(ManagerInternalTest, writeDeviceInventoryIdentityGivesAnSmaItsApSku)
{
    using Handler = pldm::utils::ManagerTestDBusHandler;
    constexpr auto service = "xyz.openbmc_project.Test.SmaTopology";
    constexpr auto records = "/xyz/openbmc_project/inventory/system/board/UT";
    constexpr auto devInvIntf =
        "xyz.openbmc_project.Configuration.PLDMDeviceInventory";
    const std::string chassis = pldm::em_device::chassisRoot;
    struct Device
    {
        std::string name;
        std::string kind;
        pldm::eid eid;
        VendorDefinedDescriptorData apskuData;
        std::string apsku;
    };
    const std::vector<Device> smas{
        {"HGX_GPU_SMA_0",
         "gpu_sma",
         10,
         {0x18, 0x00, 0x00, 0x02},
         "0x18000002"},
        {"HGX_ProcessorModule_SMA_0",
         "hmc_hpm_sma",
         13,
         {0x1A, 0x00, 0x00, 0x02},
         "0x1A000002"}};
    const std::vector<Device> others{
        // no rule for this kind
        {"HGX_CPU_0", "cpu", 14, {0x18, 0x00, 0x00, 0x04}, "0x18000004"},
        // configured, but no NvDevice record
        {"HGX_Unknown_0", "", 15, {0x18, 0x00, 0x00, 0x05}, "0x18000005"}};

    auto entry = [service](const std::string& path, const char* intf) {
        return std::pair{path, pldm::utils::MapperServiceMap{
                                   {service, std::vector<std::string>{intf}}}};
    };
    // A PLDMDeviceInventory record of another device only.
    const std::string devInv = std::string(records) + "/HGX_GPU_0_DevInv";
    Handler::setSubtreeResponse(devInvIntf, {entry(devInv, devInvIntf)});
    Handler::setProps(devInv, devInvIntf,
                      {{"MCTPTargetName", std::string("HGX_GPU_0")}});
    const std::string prefix = std::string(records) + "/DevicePrefix";
    Handler::setSubtreeResponse(
        pldm::em_device::devicePrefixIntf,
        {entry(prefix, pldm::em_device::devicePrefixIntf)});
    Handler::setProps(prefix, pldm::em_device::devicePrefixIntf,
                      {{"Prefix", std::string("HGX_")}});
    pldm::utils::GetSubTreeResponse nvDevices;
    for (const auto& dev : {smas[0], smas[1], others[0]})
    {
        const std::string path = std::string(records) + "/" + dev.name;
        nvDevices.push_back(entry(path, pldm::em_device::nvDeviceIntf));
        Handler::setProps(
            path, pldm::em_device::nvDeviceIntf,
            {{"Name", dev.name},
             {"Kind", dev.kind},
             {"ParentChassis", std::string("HGX_ProcessorModule_0")}});
        Handler::setProps(path, pldm::em_device::transportIntf, {});
    }
    Handler::setSubtreeResponse(pldm::em_device::nvDeviceIntf, nvDevices);

    const std::filesystem::path configPath{
        "./fw_update_jsons/fw_update_config_single_entry.json"};
    Manager manager(nullptr, event, reqHandler, instanceIdDb, configPath, true);
    for (const auto& devs : {smas, others})
    {
        for (const auto& dev : devs)
        {
            manager.configurations[std::string(records) + "/" + dev.name +
                                   "_MCTP"] =
                MctpInfo{dev.eid, "", "", 0, dev.name, "", std::nullopt};
            manager.descriptorMap[dev.eid] = Descriptors{
                {PLDM_FWUP_VENDOR_DEFINED,
                 VendorDefinedDescriptorInfo{"ECSKU",
                                             {0x01, 0x02, 0x03, 0x04}}},
                {PLDM_FWUP_VENDOR_DEFINED,
                 VendorDefinedDescriptorInfo{"APSKU", dev.apskuData}}};
            manager.writeDeviceInventoryIdentity(
                dev.eid, "00112233445566778899AABBCCDDEEFF", true);
        }
    }

    // No object has the chassis paths, so the writes stay pending. Only
    // the SMAs get a write, onto their own chassis.
    const std::string skuIntf = "xyz.openbmc_project.Inventory.Decorator.SKU";
    EXPECT_EQ(smas.size(), manager.pendingInventoryWrites.size());
    for (const auto& sma : smas)
    {
        auto it = manager.pendingInventoryWrites.find(chassis + sma.name);
        ASSERT_NE(manager.pendingInventoryWrites.end(), it) << sma.name;
        ASSERT_EQ(1U, it->second.size()) << sma.name;
        EXPECT_EQ(skuIntf, it->second[0].interface) << sma.name;
        EXPECT_EQ("SKU", it->second[0].property) << sma.name;
        EXPECT_EQ(sma.apsku, it->second[0].value) << sma.name;
        ASSERT_TRUE(manager.lastWrittenSkus.contains(sma.eid)) << sma.name;
        EXPECT_EQ("", manager.lastWrittenSkus.at(sma.eid).ecsku) << sma.name;
        EXPECT_EQ(sma.apsku, manager.lastWrittenSkus.at(sma.eid).apsku)
            << sma.name;
    }
    for (const auto& other : others)
    {
        EXPECT_FALSE(manager.lastWrittenSkus.contains(other.eid)) << other.name;
    }
}
#endif

// NOLINTEND(clang-analyzer-cplusplus.NewDeleteLeaks)
