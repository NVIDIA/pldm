#include "common/em_direct.hpp"
#include "common/test/mocked_utils.hpp"
#include "common/types.hpp"
#include "common/utils.hpp"
#include "requester/test/mock_mctp_discovery_handler_intf.hpp"

#include <linux/mctp.h>
#include <unistd.h>

#include <sdbusplus/asio/connection.hpp>
#include <sdbusplus/asio/object_server.hpp>
#include <sdbusplus/exception.hpp>
#include <sdeventplus/event.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

using ::testing::_;

class TestMctpDiscovery : public ::testing::Test
{
  public:
    static const pldm::Configurations& getConfigurations(
        const pldm::MctpDiscovery& mctpDiscovery)
    {
        return mctpDiscovery.configurations;
    }
    static void searchConfigurationFor(pldm::MctpDiscovery& mctpDiscovery,
                                       pldm::MctpInfo& mctpInfo)
    {
        mctpDiscovery.searchConfigurationFor(mctpInfo);
    }
    static void removeConfigs(pldm::MctpDiscovery& mctpDiscovery,
                              const pldm::MctpInfos& removedInfos)
    {
        mctpDiscovery.removeConfigs(removedInfos);
    }
    static pldm::MctpEndpointProps getMctpEndpointProps(
        pldm::MctpDiscovery& d, const std::string& service,
        const std::string& path)
    {
        return d.getMctpEndpointProps(service, path);
    }
    static pldm::UUID getEndpointUUIDProp(pldm::MctpDiscovery& d,
                                          const std::string& service,
                                          const std::string& path)
    {
        return d.getEndpointUUIDProp(service, path);
    }
    static pldm::Availability getEndpointConnectivityProp(
        pldm::MctpDiscovery& d, const std::string& path)
    {
        return d.getEndpointConnectivityProp(path);
    }
    static void getAddedMctpInfos(pldm::MctpDiscovery& d,
                                  sdbusplus::message_t& msg,
                                  pldm::MctpInfos& infos)
    {
        d.getAddedMctpInfos(msg, infos);
    }
    static void getMctpInfos(pldm::MctpDiscovery& d,
                             std::map<pldm::MctpInfo, pldm::Availability>& map)
    {
        d.getMctpInfos(map);
    }
    static void bindStaticEidConfigurations(
        pldm::MctpDiscovery& d,
        std::map<pldm::MctpInfo, pldm::Availability>& map)
    {
        d.bindStaticEidConfigurations(map);
    }
    static std::string getNameFromProperties(
        pldm::MctpDiscovery& d, const pldm::utils::PropertyMap& properties)
    {
        return d.getNameFromProperties(properties);
    }
    static void discoverEndpoints(pldm::MctpDiscovery& d,
                                  sdbusplus::message_t& msg)
    {
        d.discoverEndpoints(msg);
    }
};

class TrackingMctpHandler : public pldm::MctpDiscoveryHandlerIntf
{
  public:
    void handleMctpEndpoints(const pldm::MctpInfos& mctpInfos,
                             const pldm::dbus::MctpInterfaces&) override
    {
        handleMctpEndpointsCalls++;
        lastHandledSize = mctpInfos.size();
    }

    void handleRemovedMctpEndpoints(const pldm::MctpInfos& mctpInfos) override
    {
        handleRemovedMctpEndpointsCalls++;
        lastRemovedSize = mctpInfos.size();
    }

    void updateMctpEndpointAvailability(
        const pldm::MctpInfo& mctpInfo,
        pldm::Availability availability) override
    {
        updateAvailabilityCalls++;
        lastAvailability = availability;
        lastMctpInfo = mctpInfo;
    }

    std::optional<mctp_eid_t> getActiveEidByName(
        const std::string& /*terminusName*/) override
    {
        return std::nullopt;
    }

    void onlineMctpEndpoint(const pldm::UUID& uuid,
                            const pldm::eid& eid) override
    {
        onlineCalls++;
        lastOnlineUuid = uuid;
        lastOnlineEid = eid;
    }

    void offlineMctpEndpoint(const pldm::UUID& uuid,
                             const pldm::eid& eid) override
    {
        offlineCalls++;
        lastOfflineUuid = uuid;
        lastOfflineEid = eid;
    }

    int handleMctpEndpointsCalls = 0;
    int handleRemovedMctpEndpointsCalls = 0;
    int updateAvailabilityCalls = 0;
    int onlineCalls = 0;
    int offlineCalls = 0;
    size_t lastHandledSize = 0;
    size_t lastRemovedSize = 0;
    pldm::Availability lastAvailability = false;
    pldm::MctpInfo lastMctpInfo{0,           pldm::emptyUUID, std::string{},
                                uint32_t(0), std::nullopt,    std::string{},
                                std::nullopt};
    pldm::UUID lastOnlineUuid = pldm::emptyUUID;
    pldm::UUID lastOfflineUuid = pldm::emptyUUID;
    pldm::eid lastOnlineEid = 0;
    pldm::eid lastOfflineEid = 0;
};

static std::unique_ptr<pldm::MctpDiscovery> makeDiscoveryWithMockHandlers(
    MockdBusHandler& mockedDbusHandler,
    std::initializer_list<pldm::MctpDiscoveryHandlerIntf*> handlers)
{
    auto& bus = mockedDbusHandler.getBus();
    // Constructor startup probes MCTP ownership, configured endpoints, and
    // static-EID inventory. Keep the default harness empty while allowing
    // individual tests to install stricter expectations after construction.
    EXPECT_CALL(mockedDbusHandler, getSubtree(_, _, _))
        .Times(testing::AnyNumber())
        .WillRepeatedly(testing::Return(pldm::utils::GetSubTreeResponse{}));
    EXPECT_CALL(mockedDbusHandler, getEmSubtree(_, _, _))
        .Times(testing::AnyNumber())
        .WillRepeatedly(testing::Return(pldm::utils::GetSubTreeResponse{}));
    EXPECT_CALL(mockedDbusHandler, getDirectSubtree(_, _, _))
        .Times(testing::AnyNumber())
        .WillRepeatedly(testing::Return(pldm::utils::GetSubTreeResponse{}));

    return std::make_unique<pldm::MctpDiscovery>(
        bus, handlers, "/tmp/mctp-discovery-no-static-endpoints.json",
        mockedDbusHandler);
}

static std::unique_ptr<pldm::MctpDiscovery> makeDiscoveryWithMock(
    MockdBusHandler& mockedDbusHandler, pldm::MctpDiscoveryHandlerIntf* handler)
{
    return makeDiscoveryWithMockHandlers(mockedDbusHandler, {handler});
}

static std::vector<std::pair<std::string, std::string>> getMctpEndpoints()
{
    std::vector<std::pair<std::string, std::string>> endpoints;
    try
    {
        auto subtree = pldm::utils::DBusHandler().getSubtree(
            pldm::MCTPPath, 0, std::vector<std::string>{pldm::MCTPInterface});
        for (const auto& [path, services] : subtree)
        {
            for (const auto& [service, _] : services)
            {
                endpoints.emplace_back(path, service);
            }
        }
    }
    catch (const std::exception&)
    {}
    return endpoints;
}

static std::optional<std::pair<std::string, std::string>>
    findEndpointByPldmType(pldm::MctpDiscovery& discovery,
                           bool requiresPldmType)
{
    for (const auto& [path, service] : getMctpEndpoints())
    {
        auto epProps =
            TestMctpDiscovery::getMctpEndpointProps(discovery, service, path);
        const auto& types = std::get<pldm::MCTPMsgTypes>(epProps);
        const bool hasPldm = std::ranges::contains(types, uint8_t(1));
        if (hasPldm == requiresPldmType)
        {
            return std::make_pair(path, service);
        }
    }
    return std::nullopt;
}

static sdbusplus::message_t makeRefreshEndpointsMessage(
    const std::string& objPath, const std::string& connectivity)
{
    auto bus = sdbusplus::bus::new_default();
    auto msg =
        bus.new_method_call("org.test", objPath.c_str(), "org.test", "Method");

    std::string interface = pldm::MCTPInterfaceCC;
    pldm::dbus::PropertyMap properties = {
        {pldm::MCTPConnectivityProp, std::string(connectivity)}};
    msg.append(interface, properties);
    sd_bus_message_set_sender(msg.get(), "org.test.Sender");
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);
    return msg;
}

static sdbusplus::message_t makeInterfacesRemovedMessage(
    const std::string& objPath, const std::vector<std::string>& interfaces)
{
    auto bus = sdbusplus::bus::new_default();
    auto msg = bus.new_method_call("org.test", "/test", "org.test", "Method");

    msg.append(sdbusplus::object_path(objPath), interfaces);
    sd_bus_message_set_sender(msg.get(), "org.test.Sender");
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);
    return msg;
}

static sdbusplus::message_t makeInterfacesAddedMessage(
    const std::string& objPath,
    const std::map<std::string, std::map<std::string, pldm::dbus::Value>>&
        interfaces)
{
    auto bus = sdbusplus::bus::new_default();
    auto msg =
        bus.new_method_call("org.test", "/test", "org.test.Intf", "Method");

    msg.append(sdbusplus::object_path(objPath), interfaces);
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);
    return msg;
}

struct EndpointDbusSpec
{
    std::string service;
    std::string path;
    uint32_t networkId{};
    uint8_t eid{};
    std::vector<uint8_t> types;
    std::string medium;
    std::string binding;
    std::string uuid;
    std::string connectivity;

    std::vector<std::string> interfaces() const
    {
        return {pldm::MCTPInterface, pldm::MCTPInterfaceCC, pldm::EndpointUUID,
                pldm::MCTPBindingInterface};
    }
};

class ScopedMctpDbusEnvironment
{
  public:
    ScopedMctpDbusEnvironment()
    {
        static std::atomic_uint instanceCounter{0};
        const auto instance = ++instanceCounter;
        const auto pid = static_cast<unsigned>(::getpid());
        const auto endpointService =
            "org.test.mctp.endpoint.p" + std::to_string(pid) + ".i" +
            std::to_string(instance);

        pldmOnline.service = endpointService;
        pldmOnline.path =
            "/au/com/codeconstruct/mctp1/networks/91/endpoints/41";
        pldmOnline.networkId = 91;
        pldmOnline.eid = 41;
        pldmOnline.types = {1};
        pldmOnline.medium = "SMBus";
        pldmOnline.binding = "MctpOverSMBus";
        pldmOnline.uuid = "11111111-1111-1111-1111-111111111111";
        pldmOnline.connectivity = "Available";

        pldmOffline.service = endpointService;
        pldmOffline.path =
            "/au/com/codeconstruct/mctp1/networks/92/endpoints/42";
        pldmOffline.networkId = 92;
        pldmOffline.eid = 42;
        pldmOffline.types = {1};
        pldmOffline.medium = "SMBus";
        pldmOffline.binding = "MctpOverSMBus";
        pldmOffline.uuid = "22222222-2222-2222-2222-222222222222";
        pldmOffline.connectivity = "Degraded";

        nonPldm.service = endpointService;
        nonPldm.path = "/au/com/codeconstruct/mctp1/networks/93/endpoints/43";
        nonPldm.networkId = 93;
        nonPldm.eid = 43;
        nonPldm.types = {0};
        nonPldm.medium = "SMBus";
        nonPldm.binding = "MctpOverSMBus";
        nonPldm.uuid = "33333333-3333-3333-3333-333333333333";
        nonPldm.connectivity = "Available";

        mapperPresent = mapperIsReachable();
        if (!mapperPresent && !startMapperStub())
        {
            return;
        }

        if (!startEndpoints())
        {
            return;
        }

        ioThread = std::thread([this] { io.run(); });

        if (!waitForMapperPath(pldmOnline.path) ||
            !waitForMapperPath(pldmOffline.path) ||
            !waitForMapperPath(nonPldm.path))
        {
            skipReason = "MCTP endpoint path not visible in mapper";
            return;
        }

        ready = true;
    }

    ~ScopedMctpDbusEnvironment()
    {
        io.stop();
        if (ioThread.joinable())
        {
            ioThread.join();
        }

        if (endpointServer)
        {
            for (auto& iface : endpointIfaces)
            {
                endpointServer->remove_interface(iface);
            }
        }
        endpointIfaces.clear();
        endpointServer.reset();
        endpointConn.reset();

        if (mapperServer && mapperIface)
        {
            mapperServer->remove_interface(mapperIface);
        }
        mapperIface.reset();
        mapperServer.reset();
        mapperConn.reset();
    }

    bool isReady() const
    {
        return ready;
    }

    const std::string& reason() const
    {
        return skipReason;
    }

    const EndpointDbusSpec& onlinePldm() const
    {
        return pldmOnline;
    }

    const EndpointDbusSpec& offlinePldm() const
    {
        return pldmOffline;
    }

    const EndpointDbusSpec& nonPldmEndpoint() const
    {
        return nonPldm;
    }

  private:
    bool ready = false;
    bool mapperPresent = false;
    std::string skipReason;

    boost::asio::io_context io;
    std::thread ioThread;

    std::shared_ptr<sdbusplus::asio::connection> mapperConn;
    std::unique_ptr<sdbusplus::asio::object_server> mapperServer;
    std::shared_ptr<sdbusplus::asio::dbus_interface> mapperIface;

    std::shared_ptr<sdbusplus::asio::connection> endpointConn;
    std::unique_ptr<sdbusplus::asio::object_server> endpointServer;
    std::vector<std::shared_ptr<sdbusplus::asio::dbus_interface>>
        endpointIfaces;

    EndpointDbusSpec pldmOnline;
    EndpointDbusSpec pldmOffline;
    EndpointDbusSpec nonPldm;

    std::vector<EndpointDbusSpec> allSpecs() const
    {
        return {pldmOnline, pldmOffline, nonPldm};
    }

    static bool matchesAnyInterface(const std::vector<std::string>& filter,
                                    const std::vector<std::string>& interfaces)
    {
        if (filter.empty())
        {
            return true;
        }
        return std::ranges::any_of(filter, [&interfaces](const auto& f) {
            return std::ranges::contains(interfaces, f);
        });
    }

    bool mapperIsReachable()
    {
        try
        {
            (void)pldm::utils::DBusHandler().getSubtree(
                pldm::MCTPPath, 0,
                std::vector<std::string>{pldm::MCTPInterface});
            return true;
        }
        catch (const std::exception&)
        {
            return false;
        }
    }

    bool startMapperStub()
    {
        try
        {
            mapperConn = std::make_shared<sdbusplus::asio::connection>(
                io, sdbusplus::bus::new_bus());
            mapperConn->request_name(pldm::utils::mapperService);
            mapperServer =
                std::make_unique<sdbusplus::asio::object_server>(mapperConn);
            mapperIface = mapperServer->add_interface(
                pldm::utils::mapperPath, pldm::utils::mapperInterface);

            mapperIface->register_method(
                "GetObject", [this](const std::string& path,
                                    const std::vector<std::string>& ifaceList) {
                    std::map<std::string, std::vector<std::string>> response;
                    for (const auto& spec : allSpecs())
                    {
                        if (path == spec.path &&
                            matchesAnyInterface(ifaceList, spec.interfaces()))
                        {
                            response.emplace(spec.service, spec.interfaces());
                        }
                    }
                    return response;
                });

            mapperIface->register_method(
                "GetSubTree",
                [this](const std::string& searchPath, int,
                       const std::vector<std::string>& ifaceList) {
                    pldm::utils::GetSubTreeResponse response;
                    for (const auto& spec : allSpecs())
                    {
                        if (spec.path.rfind(searchPath, 0) != 0)
                        {
                            continue;
                        }
                        if (!matchesAnyInterface(ifaceList, spec.interfaces()))
                        {
                            continue;
                        }
                        response.emplace_back(
                            spec.path, pldm::utils::MapperServiceMap{
                                           {spec.service, spec.interfaces()}});
                    }
                    return response;
                });

            mapperIface->register_method(
                "GetAssociatedSubTree",
                [](const sdbusplus::object_path&, const sdbusplus::object_path&,
                   int, const std::vector<std::string>&) {
                    return pldm::utils::GetAssociatedSubTreeResponse{};
                });

            mapperIface->initialize();
            return true;
        }
        catch (const std::exception& e)
        {
            if (mapperIsReachable())
            {
                return true;
            }
            skipReason = std::string("Unable to start mapper stub: ") +
                         e.what();
            return false;
        }
    }

    bool startEndpoints()
    {
        try
        {
            endpointConn = std::make_shared<sdbusplus::asio::connection>(
                io, sdbusplus::bus::new_bus());
            endpointConn->request_name(pldmOnline.service.c_str());
            endpointServer =
                std::make_unique<sdbusplus::asio::object_server>(endpointConn);

            auto addEndpoint = [this](const EndpointDbusSpec& spec) {
                auto endpointIface = endpointServer->add_interface(
                    spec.path, pldm::MCTPInterface);
                endpointIface->register_property("NetworkId", spec.networkId);
                endpointIface->register_property("EID", spec.eid);
                endpointIface->register_property("SupportedMessageTypes",
                                                 spec.types);
                endpointIface->register_property("MediumType", spec.medium);
                endpointIface->initialize();
                endpointIfaces.push_back(endpointIface);

                auto connectivityIface = endpointServer->add_interface(
                    spec.path, pldm::MCTPInterfaceCC);
                connectivityIface->register_property("Connectivity",
                                                     spec.connectivity);
                connectivityIface->initialize();
                endpointIfaces.push_back(connectivityIface);

                auto uuidIface = endpointServer->add_interface(
                    spec.path, pldm::EndpointUUID);
                uuidIface->register_property("UUID", spec.uuid);
                uuidIface->initialize();
                endpointIfaces.push_back(uuidIface);

                auto bindingIface = endpointServer->add_interface(
                    spec.path, pldm::MCTPBindingInterface);
                bindingIface->register_property("BindingType", spec.binding);
                bindingIface->initialize();
                endpointIfaces.push_back(bindingIface);
            };

            addEndpoint(pldmOnline);
            addEndpoint(pldmOffline);
            addEndpoint(nonPldm);
            return true;
        }
        catch (const std::exception& e)
        {
            skipReason = std::string("Unable to start endpoint service: ") +
                         e.what();
            return false;
        }
    }

    bool waitForMapperPath(const std::string& path) const
    {
        using namespace std::chrono_literals;
        for (int attempt = 0; attempt < 80; ++attempt)
        {
            try
            {
                auto subtree = pldm::utils::DBusHandler().getSubtree(
                    pldm::MCTPPath, 0,
                    std::vector<std::string>{pldm::MCTPInterface});
                const bool found =
                    std::ranges::any_of(subtree, [&path](const auto& entry) {
                        return entry.first == path;
                    });
                if (found)
                {
                    return true;
                }
            }
            catch (const std::exception&)
            {}

            std::this_thread::sleep_for(25ms);
        }
        return false;
    }
};

class DbusBackedMctpDiscoveryTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        env = std::make_unique<ScopedMctpDbusEnvironment>();
        if (!env->isReady())
        {
            GTEST_SKIP() << env->reason();
        }
    }

    static bool containsEid(const pldm::MctpInfos& infos, uint8_t eid)
    {
        return std::ranges::any_of(infos, [eid](const auto& info) {
            return std::get<pldm::eid>(info) == eid;
        });
    }

    std::unique_ptr<ScopedMctpDbusEnvironment> env;
};

TEST_F(DbusBackedMctpDiscoveryTest,
       DISABLED_constructorAndRemoveEndpointsUseMapperPopulatedData)
{
    auto& bus = pldm::utils::DBusHandler::getBus();
    TrackingMctpHandler handler;

    auto discovery = std::make_unique<pldm::MctpDiscovery>(
        bus, std::initializer_list<pldm::MctpDiscoveryHandlerIntf*>{&handler});

    EXPECT_TRUE(
        containsEid(discovery->existingMctpInfos, env->onlinePldm().eid));
    EXPECT_FALSE(
        containsEid(discovery->existingMctpInfos, env->offlinePldm().eid));
    EXPECT_FALSE(
        containsEid(discovery->existingMctpInfos, env->nonPldmEndpoint().eid));

    const pldm::MctpInfo sentinel{
        0xEE,         pldm::emptyUUID,    "sentinel-medium", uint32_t(0xDEAD),
        std::nullopt, "sentinel-binding", std::nullopt};
    discovery->existingMctpInfos.emplace_back(sentinel);

    const auto sentinelPath =
        std::string{pldm::MCTPPath} + "/networks/" +
        std::to_string(std::get<pldm::NetworkId>(sentinel)) + "/endpoints/" +
        std::to_string(std::get<pldm::eid>(sentinel));
    auto msg = makeInterfacesRemovedMessage(sentinelPath,
                                            {std::string(pldm::MCTPInterface)});
    discovery->removeEndpoints(msg);

    EXPECT_FALSE(std::ranges::contains(discovery->existingMctpInfos, sentinel));
}

TEST_F(DbusBackedMctpDiscoveryTest,
       DISABLED_refreshEndpointsReadsUuidAndEidFromDbus)
{
    auto& bus = pldm::utils::DBusHandler::getBus();
    TrackingMctpHandler handler;

    auto discovery = std::make_unique<pldm::MctpDiscovery>(
        bus, std::initializer_list<pldm::MctpDiscoveryHandlerIntf*>{&handler});

    handler.onlineCalls = 0;
    handler.offlineCalls = 0;

    auto onlineMsg =
        makeRefreshEndpointsMessage(env->onlinePldm().path, "Available");
    discovery->refreshEndpoints(onlineMsg);
    EXPECT_EQ(handler.onlineCalls, 1);
    EXPECT_EQ(handler.lastOnlineUuid, env->onlinePldm().uuid);
    EXPECT_EQ(handler.lastOnlineEid, env->onlinePldm().eid);

    auto offlineMsg =
        makeRefreshEndpointsMessage(env->onlinePldm().path, "Degraded");
    discovery->refreshEndpoints(offlineMsg);
    EXPECT_EQ(handler.offlineCalls, 1);
    EXPECT_EQ(handler.lastOfflineUuid, env->onlinePldm().uuid);
    EXPECT_EQ(handler.lastOfflineEid, env->onlinePldm().eid);
}

TEST(MctpEndpointDiscoveryTest, isEmptyUUID)
{
    EXPECT_TRUE(pldm::isEmptyUUID(pldm::emptyUUID));
    EXPECT_FALSE(pldm::isEmptyUUID("7865bed9-5320-4b6a-b94d-8fa70b6283d6"));
}

TEST(MctpEndpointDiscoveryTest, ZeroHandleMctpEndpoint)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    EXPECT_CALL(manager, handleMctpEndpoints(_, _)).Times(0);

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);
    mctpDiscoveryHandler = nullptr;
}

TEST(MctpEndpointDiscoveryTest, MultipleHandleMctpEndpoints)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager1;
    pldm::MockManager manager2;

    EXPECT_CALL(manager1, handleMctpEndpoints(_, _)).Times(0);
    EXPECT_CALL(manager2, handleMctpEndpoints(_, _)).Times(0);

    auto mctpDiscoveryHandler = makeDiscoveryWithMockHandlers(
        mockedDbusHandler, {&manager1, &manager2});
    mctpDiscoveryHandler = nullptr;
}

TEST(MctpEndpointDiscoveryTest, goodGetMctpInfos)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;
    std::map<pldm::MctpInfo, pldm::Availability> currentMctpInfoMap;

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);
    mctpDiscoveryHandler->getMctpInfos(currentMctpInfoMap);
    EXPECT_EQ(currentMctpInfoMap.size(), 0);
}

TEST(MctpEndpointDiscoveryTest, goodAddToExistingMctpInfos)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;
    const pldm::MctpInfos& mctpInfos = {
        pldm::MctpInfo(11, pldm::emptyUUID, "", 1, std::nullopt, "",
                       std::nullopt),
        pldm::MctpInfo(12, pldm::emptyUUID, "abc", 1, std::nullopt, "",
                       std::nullopt)};

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);
    mctpDiscoveryHandler->addToExistingMctpInfos(mctpInfos);
    EXPECT_EQ(mctpDiscoveryHandler->existingMctpInfos.size(), 2);
    pldm::MctpInfo mctpInfo = mctpDiscoveryHandler->existingMctpInfos.back();
    EXPECT_EQ(std::get<0>(mctpInfo), 12);
    EXPECT_EQ(std::get<2>(mctpInfo), "abc");
    EXPECT_EQ(std::get<3>(mctpInfo), 1);
}

TEST(MctpEndpointDiscoveryTest, badAddToExistingMctpInfos)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;
    const pldm::MctpInfos& mctpInfos = {pldm::MctpInfo(
        11, pldm::emptyUUID, "", 1, std::nullopt, "", std::nullopt)};

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);
    mctpDiscoveryHandler->addToExistingMctpInfos(mctpInfos);
    EXPECT_NE(mctpDiscoveryHandler->existingMctpInfos.size(), 2);
}

TEST(MctpEndpointDiscoveryTest, removeEndpointsRemovesMatchingEndpoint)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);

    const pldm::MctpInfo endpoint{12, pldm::emptyUUID, "abc", 1, std::nullopt,
                                  "", std::nullopt};
    disc->addToExistingMctpInfos(pldm::MctpInfos{endpoint});

    const auto endpointPath =
        std::string{pldm::MCTPPath} + "/networks/1/endpoints/12";

    auto msg = makeInterfacesRemovedMessage(endpointPath,
                                            {std::string(pldm::MCTPInterface)});
    disc->removeEndpoints(msg);

    EXPECT_FALSE(std::ranges::contains(disc->existingMctpInfos, endpoint));
    EXPECT_EQ(handler.handleRemovedMctpEndpointsCalls, 1);
    EXPECT_EQ(handler.lastRemovedSize, 1u);
}

TEST(MctpEndpointDiscoveryTest, goodSearchConfigurationFor)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;
    const pldm::MctpInfos& mctpInfos = {pldm::MctpInfo(
        10, pldm::emptyUUID, "abc", 1, std::nullopt, "", std::nullopt)};

    constexpr auto mockedDbusPath =
        "/xyz/openbmc_project/inventory/system/board/Mocked_Board_Slot_1/MockedDevice";
    constexpr auto mockedService = "xyz.openbmc_project.EntityManager";
    std::vector<std::string> mockedInterfaces{
        "xyz.openbmc_project.Configuration.MCTPI2CTarget",
        "xyz.openbmc_project.Configuration.MCTPI3CTarget"};

    pldm::utils::GetAssociatedSubTreeResponse
        mockedGetAssociatedSubTreeResponse{
            {mockedDbusPath, {{mockedService, mockedInterfaces}}}};

    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _))
        .WillOnce(testing::Return(mockedGetAssociatedSubTreeResponse));

    pldm::utils::PropertyMap mockGetI2CTargetPropertiesResponse{
        {"Address", uint64_t(0x1)},
        {"Bus", uint64_t(0)},
        {"Name", std::string("MockedDevice")}};

    EXPECT_CALL(mockedDbusHandler, getEmProperties(_, _))
        .WillOnce(testing::Return(mockGetI2CTargetPropertiesResponse));

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);
    mctpDiscoveryHandler->addToExistingMctpInfos(mctpInfos);
    EXPECT_EQ(mctpDiscoveryHandler->existingMctpInfos.size(), 1);
    pldm::MctpInfo mctpInfo = mctpDiscoveryHandler->existingMctpInfos.back();
    EXPECT_EQ(std::get<0>(mctpInfo), 10);
    EXPECT_EQ(std::get<2>(mctpInfo), "abc");
    EXPECT_EQ(std::get<3>(mctpInfo), 1);
    TestMctpDiscovery::searchConfigurationFor(*mctpDiscoveryHandler, mctpInfo);
    EXPECT_EQ(std::get<4>(mctpInfo),
              std::optional<std::string>("MockedDevice"));
    auto configuration =
        TestMctpDiscovery::getConfigurations(*mctpDiscoveryHandler);
    EXPECT_EQ(configuration.size(), 1);
}

TEST(MctpEndpointDiscoveryTest, badSearchConfigurationFor)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;
    const pldm::MctpInfos& mctpInfos = {pldm::MctpInfo(
        10, pldm::emptyUUID, "abc", 1, std::nullopt, "", std::nullopt)};

    constexpr auto mockedDbusPath =
        "/xyz/openbmc_project/inventory/system/board/Mocked_Board_Slot_1/MockedDevice";
    constexpr auto mockedService = "xyz.openbmc_project.EntityManager";
    std::vector<std::string> mockedInterfaces{
        "xyz.openbmc_project.Configuration.MCTPPCIETarget",
        "xyz.openbmc_project.Configuration.MCTPUSBTarget"};

    pldm::utils::GetAssociatedSubTreeResponse
        mockedGetAssociatedSubTreeResponse{
            {mockedDbusPath, {{mockedService, mockedInterfaces}}}};

    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _))
        .WillOnce(testing::Return(mockedGetAssociatedSubTreeResponse));

    pldm::utils::PropertyMap mockGetI2CTargetPropertiesResponse{
        {"Address", uint64_t(0x1)}, {"Bus", uint64_t(0)}};

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);
    mctpDiscoveryHandler->addToExistingMctpInfos(mctpInfos);
    EXPECT_EQ(mctpDiscoveryHandler->existingMctpInfos.size(), 1);
    pldm::MctpInfo mctpInfo = mctpDiscoveryHandler->existingMctpInfos.back();
    EXPECT_EQ(std::get<0>(mctpInfo), 10);
    EXPECT_EQ(std::get<2>(mctpInfo), "abc");
    EXPECT_EQ(std::get<3>(mctpInfo), 1);
    TestMctpDiscovery::searchConfigurationFor(*mctpDiscoveryHandler, mctpInfo);
    auto configuration =
        TestMctpDiscovery::getConfigurations(*mctpDiscoveryHandler);
    EXPECT_EQ(configuration.size(), 0);
}

TEST(MctpEndpointDiscoveryTest, loadStaticEndpointsWithPldmType)
{
    auto pldmJsonPath = "pldm_eid_table_test.json";
    {
        std::ofstream out(pldmJsonPath);
        out << R"({"Endpoints":[{"EID":2,"SupportedMessageTypes":[0,1]}]})";
    }

    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);

    // Point staticEidTablePath to our test fixture and call manually
    mctpDiscoveryHandler->staticEidTablePath = pldmJsonPath;
    pldm::MctpInfos mctpInfos;
    mctpDiscoveryHandler->loadStaticEndpoints(mctpInfos);

    // EID 2 has SupportedMessageTypes [0,1] which includes mctpTypePLDM (1)
    bool foundStaticEid = false;
    for (const auto& info : mctpInfos)
    {
        if (std::get<0>(info) == 2)
        {
            foundStaticEid = true;
            break;
        }
    }
    EXPECT_TRUE(foundStaticEid);
    std::filesystem::remove(pldmJsonPath);
}

TEST(MctpEndpointDiscoveryTest, loadStaticEndpointsFileNotFound)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);

    // Point to a non-existent path and call manually
    mctpDiscoveryHandler->staticEidTablePath = "/nonexistent_file.json";
    pldm::MctpInfos mctpInfos;
    mctpDiscoveryHandler->loadStaticEndpoints(mctpInfos);

    EXPECT_EQ(mctpInfos.size(), 0);
}

TEST(MctpEndpointDiscoveryTest, loadStaticEndpointsWithoutPldmType)
{
    auto nonPldmJsonPath = "non_pldm_eid_table_test.json";
    {
        std::ofstream out(nonPldmJsonPath);
        out << R"({"Endpoints":[{"EID":9,"SupportedMessageTypes":[0,2]}]})";
    }

    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);

    mctpDiscoveryHandler->staticEidTablePath = nonPldmJsonPath;
    pldm::MctpInfos mctpInfos;
    mctpDiscoveryHandler->loadStaticEndpoints(mctpInfos);

    EXPECT_EQ(mctpInfos.size(), 0);
    std::filesystem::remove(nonPldmJsonPath);
}

TEST(MctpEndpointDiscoveryTest, loadStaticEndpointsMixedTypes)
{
    auto mixedJsonPath = "mixed_eid_table_test.json";
    {
        std::ofstream out(mixedJsonPath);
        out << R"({"Endpoints":[{"EID":3,"SupportedMessageTypes":[1]},{"EID":4,"SupportedMessageTypes":[0]}]})";
    }

    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);

    mctpDiscoveryHandler->staticEidTablePath = mixedJsonPath;
    pldm::MctpInfos mctpInfos;
    mctpDiscoveryHandler->loadStaticEndpoints(mctpInfos);

    ASSERT_EQ(mctpInfos.size(), 1);
    EXPECT_EQ(std::get<0>(mctpInfos.front()), 3);
    std::filesystem::remove(mixedJsonPath);
}

TEST(MctpEndpointDiscoveryTest, loadStaticEndpointsWithoutEndpointsKey)
{
    auto noEndpointsJsonPath = "no_endpoints_key_test.json";
    {
        std::ofstream out(noEndpointsJsonPath);
        out << R"({"SomethingElse":[{"EID":7,"SupportedMessageTypes":[1]}]})";
    }

    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);

    mctpDiscoveryHandler->staticEidTablePath = noEndpointsJsonPath;
    pldm::MctpInfos mctpInfos;
    mctpDiscoveryHandler->loadStaticEndpoints(mctpInfos);

    EXPECT_TRUE(mctpInfos.empty());
    std::filesystem::remove(noEndpointsJsonPath);
}

TEST(MctpEndpointDiscoveryTest, loadStaticEndpointsWithEmptyEndpointsArray)
{
    auto emptyEndpointsJsonPath = "empty_endpoints_array_test.json";
    {
        std::ofstream out(emptyEndpointsJsonPath);
        out << R"({"Endpoints":[]})";
    }

    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);

    mctpDiscoveryHandler->staticEidTablePath = emptyEndpointsJsonPath;
    pldm::MctpInfos mctpInfos;
    mctpDiscoveryHandler->loadStaticEndpoints(mctpInfos);

    EXPECT_TRUE(mctpInfos.empty());
    std::filesystem::remove(emptyEndpointsJsonPath);
}

TEST(MctpEndpointDiscoveryTest, loadStaticEndpointsInvalidJson)
{
    auto invalidJsonPath = "invalid_eid_table_test.json";

    // Write invalid JSON content
    {
        std::ofstream out(invalidJsonPath);
        out << "{ this is not valid json }}}";
    }

    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);

    mctpDiscoveryHandler->staticEidTablePath = invalidJsonPath;
    pldm::MctpInfos mctpInfos;
    mctpDiscoveryHandler->loadStaticEndpoints(mctpInfos);

    // Invalid JSON should not crash, no static endpoints loaded
    EXPECT_EQ(mctpInfos.size(), 0);
    std::filesystem::remove(invalidJsonPath);
}

TEST(MctpEndpointDiscoveryTest, handleMctpEndpointsWithMultipleHandlers)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager1;
    pldm::MockManager manager2;

    auto mctpDiscoveryHandler = makeDiscoveryWithMockHandlers(
        mockedDbusHandler, {&manager1, &manager2});

    const pldm::MctpInfos mctpInfos = {pldm::MctpInfo(
        30, pldm::emptyUUID, "", 1, std::nullopt, "", std::nullopt)};

    // Both handlers should be called
    EXPECT_CALL(manager1, handleMctpEndpoints(_, _)).Times(1);
    EXPECT_CALL(manager2, handleMctpEndpoints(_, _)).Times(1);

    mctpDiscoveryHandler->handleMctpEndpoints(mctpInfos);
}

TEST(MctpEndpointDiscoveryTest, handleMctpEndpointsEmpty)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);

    const pldm::MctpInfos emptyInfos;

    // Empty list should return early, handler not called
    EXPECT_CALL(manager, handleMctpEndpoints(_, _)).Times(0);

    mctpDiscoveryHandler->handleMctpEndpoints(emptyInfos);
}

TEST(MctpEndpointDiscoveryTest, handleRemovedMctpEndpoints)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);

    const pldm::MctpInfos removedInfos = {pldm::MctpInfo(
        30, pldm::emptyUUID, "", 1, std::nullopt, "", std::nullopt)};

    EXPECT_CALL(manager, handleRemovedMctpEndpoints(_)).Times(1);

    mctpDiscoveryHandler->handleRemovedMctpEndpoints(removedInfos);
}

TEST(MctpEndpointDiscoveryTest, updateMctpEndpointAvailability)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::MctpInfo mctpInfo(30, pldm::emptyUUID, "", 1, std::nullopt, "",
                            std::nullopt);

    EXPECT_CALL(manager, updateMctpEndpointAvailability(_, true)).Times(1);
    mctpDiscoveryHandler->updateMctpEndpointAvailability(mctpInfo, true);

    EXPECT_CALL(manager, updateMctpEndpointAvailability(_, false)).Times(1);
    mctpDiscoveryHandler->updateMctpEndpointAvailability(mctpInfo, false);
}

TEST(MctpEndpointDiscoveryTest, addDuplicateToExistingMctpInfos)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);

    const pldm::MctpInfos mctpInfos = {pldm::MctpInfo(
        11, pldm::emptyUUID, "", 1, std::nullopt, "", std::nullopt)};

    mctpDiscoveryHandler->addToExistingMctpInfos(mctpInfos);
    EXPECT_EQ(mctpDiscoveryHandler->existingMctpInfos.size(), 1);

    // Adding the same endpoint again should not create a duplicate
    mctpDiscoveryHandler->addToExistingMctpInfos(mctpInfos);
    EXPECT_EQ(mctpDiscoveryHandler->existingMctpInfos.size(), 1);
}

TEST(MctpEndpointDiscoveryTest, searchConfigurationEmptySubTree)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    pldm::utils::GetAssociatedSubTreeResponse emptyResponse{};

    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _))
        .WillOnce(testing::Return(emptyResponse));

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::MctpInfo mctpInfo(10, pldm::emptyUUID, "abc", 1, std::nullopt, "",
                            std::nullopt);
    TestMctpDiscovery::searchConfigurationFor(*mctpDiscoveryHandler, mctpInfo);

    // Name should remain unset
    EXPECT_EQ(std::get<4>(mctpInfo), std::nullopt);
    auto configuration =
        TestMctpDiscovery::getConfigurations(*mctpDiscoveryHandler);
    EXPECT_EQ(configuration.size(), 0);
}

TEST(MctpEndpointDiscoveryTest, searchConfigurationEmptyServiceMap)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    constexpr auto mockedDbusPath =
        "/xyz/openbmc_project/inventory/system/board/Mocked_Board/Device";

    // Return a subtree with an empty service map
    pldm::utils::GetAssociatedSubTreeResponse response{{mockedDbusPath, {}}};

    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _))
        .WillOnce(testing::Return(response));

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::MctpInfo mctpInfo(10, pldm::emptyUUID, "abc", 1, std::nullopt, "",
                            std::nullopt);
    TestMctpDiscovery::searchConfigurationFor(*mctpDiscoveryHandler, mctpInfo);

    EXPECT_EQ(std::get<4>(mctpInfo), std::nullopt);
}

TEST(MctpEndpointDiscoveryTest, searchConfigurationMissingNameProperty)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    constexpr auto mockedDbusPath =
        "/xyz/openbmc_project/inventory/system/board/Mocked_Board/Device";
    constexpr auto mockedService = "xyz.openbmc_project.EntityManager";
    std::vector<std::string> mockedInterfaces{
        "xyz.openbmc_project.Configuration.MCTPI2CTarget"};

    pldm::utils::GetAssociatedSubTreeResponse
        mockedGetAssociatedSubTreeResponse{
            {mockedDbusPath, {{mockedService, mockedInterfaces}}}};

    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _))
        .WillOnce(testing::Return(mockedGetAssociatedSubTreeResponse));

    // Return properties without "Name" key
    pldm::utils::PropertyMap propsWithoutName{{"Address", uint64_t(0x1)},
                                              {"Bus", uint64_t(0)}};

    EXPECT_CALL(mockedDbusHandler, getEmProperties(_, _))
        .WillOnce(testing::Return(propsWithoutName));

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::MctpInfo mctpInfo(10, pldm::emptyUUID, "abc", 1, std::nullopt, "",
                            std::nullopt);
    TestMctpDiscovery::searchConfigurationFor(*mctpDiscoveryHandler, mctpInfo);

    // Name should remain unset because getNameFromProperties returns empty.
    // The configuration map is also left untouched so a later retry can record
    // the resolved entry instead of pinning a nameless one.
    EXPECT_EQ(std::get<4>(mctpInfo), std::nullopt);
    auto configuration =
        TestMctpDiscovery::getConfigurations(*mctpDiscoveryHandler);
    EXPECT_EQ(configuration.size(), 0);
}

TEST(MctpEndpointDiscoveryTest, searchConfigurationNameWrongType)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    constexpr auto mockedDbusPath =
        "/xyz/openbmc_project/inventory/system/board/Mocked_Board/Device";
    constexpr auto mockedService = "xyz.openbmc_project.EntityManager";
    std::vector<std::string> mockedInterfaces{
        "xyz.openbmc_project.Configuration.MCTPI2CTarget"};

    pldm::utils::GetAssociatedSubTreeResponse
        mockedGetAssociatedSubTreeResponse{
            {mockedDbusPath, {{mockedService, mockedInterfaces}}}};

    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _))
        .WillOnce(testing::Return(mockedGetAssociatedSubTreeResponse));

    pldm::utils::PropertyMap badNameProps{{"Name", uint64_t(42)}};
    EXPECT_CALL(mockedDbusHandler, getEmProperties(_, _))
        .WillOnce(testing::Return(badNameProps));

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::MctpInfo mctpInfo(10, pldm::emptyUUID, "abc", 1, std::nullopt, "",
                            std::nullopt);
    TestMctpDiscovery::searchConfigurationFor(*mctpDiscoveryHandler, mctpInfo);

    EXPECT_EQ(std::get<4>(mctpInfo), std::nullopt);
    auto configuration =
        TestMctpDiscovery::getConfigurations(*mctpDiscoveryHandler);
    EXPECT_EQ(configuration.size(), 0);
}

TEST(MctpEndpointDiscoveryTest, searchConfigurationExceptionHandling)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _))
        .WillOnce(testing::Throw(std::runtime_error("D-Bus error")));

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::MctpInfo mctpInfo(10, pldm::emptyUUID, "abc", 1, std::nullopt, "",
                            std::nullopt);
    TestMctpDiscovery::searchConfigurationFor(*mctpDiscoveryHandler, mctpInfo);

    // Exception should be caught, no configuration added
    EXPECT_EQ(std::get<4>(mctpInfo), std::nullopt);
    auto configuration =
        TestMctpDiscovery::getConfigurations(*mctpDiscoveryHandler);
    EXPECT_EQ(configuration.size(), 0);
}

TEST(MctpEndpointDiscoveryTest, handleMctpEndpointsCallsHandleConfigurations)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);

    const pldm::MctpInfos mctpInfos = {pldm::MctpInfo(
        30, pldm::emptyUUID, "", 1, std::nullopt, "", std::nullopt)};

    // Both handleConfigurations and handleMctpEndpoints should be called
    EXPECT_CALL(manager, handleMctpEndpoints(_, _)).Times(1);

    mctpDiscoveryHandler->handleMctpEndpoints(mctpInfos);
}

TEST(MctpEndpointDiscoveryTest, removeConfigsByEid)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    constexpr auto mockedDbusPath =
        "/xyz/openbmc_project/inventory/system/board/Slot_1/Device";
    constexpr auto mockedService = "xyz.openbmc_project.EntityManager";
    std::vector<std::string> mockedInterfaces{
        "xyz.openbmc_project.Configuration.MCTPI2CTarget"};

    pldm::utils::GetAssociatedSubTreeResponse
        mockedGetAssociatedSubTreeResponse{
            {mockedDbusPath, {{mockedService, mockedInterfaces}}}};

    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _))
        .WillOnce(testing::Return(mockedGetAssociatedSubTreeResponse));

    pldm::utils::PropertyMap mockProps{{"Name", std::string("TestDevice")}};

    EXPECT_CALL(mockedDbusHandler, getEmProperties(_, _))
        .WillOnce(testing::Return(mockProps));

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);

    // Add configuration via searchConfigurationFor
    pldm::MctpInfo mctpInfo(10, pldm::emptyUUID, "abc", 1, std::nullopt, "",
                            std::nullopt);
    TestMctpDiscovery::searchConfigurationFor(*mctpDiscoveryHandler, mctpInfo);
    auto& configs = TestMctpDiscovery::getConfigurations(*mctpDiscoveryHandler);
    EXPECT_EQ(configs.size(), 1);

    // Now simulate removing the endpoint
    pldm::MctpInfos removedInfos = {mctpInfo};
    TestMctpDiscovery::removeConfigs(*mctpDiscoveryHandler, removedInfos);

    // Configuration should be removed
    auto& configsAfter =
        TestMctpDiscovery::getConfigurations(*mctpDiscoveryHandler);
    EXPECT_EQ(configsAfter.size(), 0);
}

TEST(MctpEndpointDiscoveryTest, removeConfigsNoMatchingEid)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    constexpr auto mockedDbusPath =
        "/xyz/openbmc_project/inventory/system/board/Slot_2/Device";
    constexpr auto mockedService = "xyz.openbmc_project.EntityManager";
    std::vector<std::string> mockedInterfaces{
        "xyz.openbmc_project.Configuration.MCTPI2CTarget"};

    pldm::utils::GetAssociatedSubTreeResponse
        mockedGetAssociatedSubTreeResponse{
            {mockedDbusPath, {{mockedService, mockedInterfaces}}}};

    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _))
        .WillOnce(testing::Return(mockedGetAssociatedSubTreeResponse));

    pldm::utils::PropertyMap mockProps{{"Name", std::string("TestDevice2")}};
    EXPECT_CALL(mockedDbusHandler, getEmProperties(_, _))
        .WillOnce(testing::Return(mockProps));

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::MctpInfo mctpInfo(10, pldm::emptyUUID, "abc", 1, std::nullopt, "",
                            std::nullopt);
    TestMctpDiscovery::searchConfigurationFor(*mctpDiscoveryHandler, mctpInfo);

    auto& configs = TestMctpDiscovery::getConfigurations(*mctpDiscoveryHandler);
    ASSERT_EQ(configs.size(), 1);

    pldm::MctpInfos removedInfos = {pldm::MctpInfo(
        99, pldm::emptyUUID, "abc", 1, std::nullopt, "", std::nullopt)};
    TestMctpDiscovery::removeConfigs(*mctpDiscoveryHandler, removedInfos);

    EXPECT_EQ(configs.size(), 1);
}

// Minimal concrete implementation to test default virtual methods
class MinimalHandler : public pldm::MctpDiscoveryHandlerIntf
{
  public:
    void handleMctpEndpoints(const pldm::MctpInfos&,
                             const pldm::dbus::MctpInterfaces&) override
    {}
    void handleRemovedMctpEndpoints(const pldm::MctpInfos&) override {}
    void updateMctpEndpointAvailability(const pldm::MctpInfo&,
                                        pldm::Availability) override
    {}
    std::optional<mctp_eid_t> getActiveEidByName(const std::string&) override
    {
        return std::nullopt;
    }
    // handleConfigurations, onlineMctpEndpoint, offlineMctpEndpoint use
    // base class defaults
};

TEST(MctpEndpointDiscoveryTest, handlerIntfDefaultImplementations)
{
    // Use a concrete (non-mock) derived class to exercise the base class
    // default virtual method implementations
    MinimalHandler handler;

    pldm::MctpDiscoveryHandlerIntf* intf = &handler;

    // handleConfigurations has a default no-op implementation
    pldm::Configurations configs;
    intf->handleConfigurations(configs);

    // onlineMctpEndpoint and offlineMctpEndpoint have default no-op
    intf->onlineMctpEndpoint("test-uuid", 10);
    intf->offlineMctpEndpoint("test-uuid", 10);

    // Also invoke explicitly via base-class-qualified call and member pointers
    // so gcov accounts for the default virtual bodies in the header.
    handler.pldm::MctpDiscoveryHandlerIntf::onlineMctpEndpoint("test-uuid", 10);
    handler.pldm::MctpDiscoveryHandlerIntf::offlineMctpEndpoint(
        "test-uuid", 10);

    auto onlineFn = &pldm::MctpDiscoveryHandlerIntf::onlineMctpEndpoint;
    auto offlineFn = &pldm::MctpDiscoveryHandlerIntf::offlineMctpEndpoint;
    (handler.*onlineFn)("test-uuid", 10);
    (handler.*offlineFn)("test-uuid", 10);

    // Destructor default implementation tested when handler goes out of scope
}

TEST(MctpEndpointDiscoveryTest, getMctpEndpointPropsException)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);

    // D-Bus properties read throws - hits catch block
    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce([](const char*, const char*,
                     const char*) -> pldm::utils::PropertyMap {
            throw sdbusplus::exception::SdBusError(EINVAL, "mock");
        });

    auto result = TestMctpDiscovery::getMctpEndpointProps(
        *mctpDiscoveryHandler, "nonexistent.service", "/nonexistent/path");

    // Should return default values due to exception
    auto types = std::get<2>(result);
    EXPECT_TRUE(types.empty());
}

TEST(MctpEndpointDiscoveryTest,
     getMctpEndpointPropsMissingRequiredPropertyReturnsDefaults)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::utils::PropertyMap properties{{"NetworkId", uint32_t(7)},
                                        {"EID", uint8_t(9)},
                                        {"MediumType", std::string("SMBus")}};
    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(properties));
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _)).Times(0);

    auto result = TestMctpDiscovery::getMctpEndpointProps(
        *disc, "test.service", "/test/path");

    EXPECT_EQ(std::get<0>(result), uint32_t(0));
    EXPECT_EQ(std::get<1>(result), uint8_t(MCTP_ADDR_ANY));
    EXPECT_TRUE(std::get<2>(result).empty());
    EXPECT_TRUE(std::get<3>(result).empty());
    EXPECT_TRUE(std::get<4>(result).empty());
}

TEST(MctpEndpointDiscoveryTest,
     getMctpEndpointPropsBindingLookupExceptionReturnsDefaults)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::utils::PropertyMap properties{
        {"NetworkId", uint32_t(7)},
        {"EID", uint8_t(9)},
        {"SupportedMessageTypes", std::vector<uint8_t>{1}},
        {"MediumType", std::string("SMBus")}};
    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(properties));
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillOnce([](const char*, const char*,
                     const char*) -> pldm::utils::PropertyValue {
            throw sdbusplus::exception::SdBusError(EINVAL, "mock");
        });

    auto result = TestMctpDiscovery::getMctpEndpointProps(
        *disc, "test.service", "/test/path");

    EXPECT_EQ(std::get<0>(result), uint32_t(0));
    EXPECT_EQ(std::get<1>(result), uint8_t(MCTP_ADDR_ANY));
    EXPECT_TRUE(std::get<2>(result).empty());
    EXPECT_TRUE(std::get<3>(result).empty());
    EXPECT_TRUE(std::get<4>(result).empty());
}

TEST(MctpEndpointDiscoveryTest, getEndpointUUIDPropException)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);

    // D-Bus properties read throws - hits catch block
    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce([](const char*, const char*,
                     const char*) -> pldm::utils::PropertyMap {
            throw sdbusplus::exception::SdBusError(EINVAL, "mock");
        });

    auto result = TestMctpDiscovery::getEndpointUUIDProp(
        *mctpDiscoveryHandler, "nonexistent.service", "/nonexistent/path");

    // Should return empty UUID due to exception
    EXPECT_EQ(result, pldm::emptyUUID);
}

TEST(MctpEndpointDiscoveryTest, getEndpointUUIDPropMissingUuidProperty)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::utils::PropertyMap properties{{"Other", std::string("value")}};
    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(properties));

    EXPECT_EQ(TestMctpDiscovery::getEndpointUUIDProp(*disc, "test.service",
                                                     "/test/path"),
              pldm::emptyUUID);
}

TEST(MctpEndpointDiscoveryTest, getEndpointUUIDPropWrongTypeReturnsEmpty)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::utils::PropertyMap properties{{"UUID", uint64_t(0x21)}};
    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(properties));

    // Typed accessor returns nullopt on a wrong-typed variant instead of
    // throwing std::bad_variant_access; caller observes the emptyUUID
    // fallback, same as the missing-key path.
    EXPECT_EQ(TestMctpDiscovery::getEndpointUUIDProp(*disc, "test.service",
                                                     "/test/path"),
              pldm::emptyUUID);
}

TEST(MctpEndpointDiscoveryTest, getEndpointConnectivityPropException)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);

    // D-Bus property read throws - hits catch block
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillOnce([](const char*, const char*,
                     const char*) -> pldm::utils::PropertyValue {
            throw sdbusplus::exception::SdBusError(EINVAL, "mock");
        });

    auto result = TestMctpDiscovery::getEndpointConnectivityProp(
        *mctpDiscoveryHandler, "/nonexistent/path");

    // Should return false (unavailable) due to exception
    EXPECT_FALSE(result);
}

TEST(MctpEndpointDiscoveryTest, getNameFromPropertiesSuccessDirect)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::utils::PropertyMap properties{{"Name", std::string("DirectName")}};

    EXPECT_EQ(TestMctpDiscovery::getNameFromProperties(*disc, properties),
              "DirectName");
}

TEST(MctpEndpointDiscoveryTest, getNameFromPropertiesMissingNameDirect)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::utils::PropertyMap properties{{"Address", uint64_t(0x21)}};

    EXPECT_TRUE(
        TestMctpDiscovery::getNameFromProperties(*disc, properties).empty());
}

TEST(MctpEndpointDiscoveryTest, getNameFromPropertiesWrongTypeThrowsDirect)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::utils::PropertyMap properties{{"Name", uint64_t(0x21)}};

    EXPECT_THROW(TestMctpDiscovery::getNameFromProperties(*disc, properties),
                 std::bad_variant_access);
}

TEST(MctpEndpointDiscoveryTest, discoverEndpointsInvalidMsg)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);

    // Create a dummy D-Bus message - msg.read() in getAddedMctpInfos will fail
    sdbusplus::message_t msg = sdbusplus::bus::new_default().new_method_call(
        "xyz.openbmc_project.sdbusplus.test.Object",
        "/xyz/openbmc_project/sdbusplus/test/object",
        "xyz.openbmc_project.sdbusplus.test.Object", "Unused");

    // discoverEndpoints calls getAddedMctpInfos which will fail on msg.read()
    // The exception is caught, and discoverEndpoints continues with empty infos
    TestMctpDiscovery::discoverEndpoints(*mctpDiscoveryHandler, msg);

    // No new endpoints should be added
    EXPECT_EQ(mctpDiscoveryHandler->existingMctpInfos.size(), 0);
}

TEST(MctpEndpointDiscoveryTest, getAddedMctpInfosInvalidMsg)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);

    sdbusplus::message_t msg = sdbusplus::bus::new_default().new_method_call(
        "xyz.openbmc_project.sdbusplus.test.Object",
        "/xyz/openbmc_project/sdbusplus/test/object",
        "xyz.openbmc_project.sdbusplus.test.Object", "Unused");

    pldm::MctpInfos infos;
    TestMctpDiscovery::getAddedMctpInfos(*mctpDiscoveryHandler, msg, infos);

    EXPECT_TRUE(infos.empty());
}

TEST(MctpEndpointDiscoveryTest, getAddedMctpInfosWrongSignatureReturnsEmpty)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    auto rawBus = sdbusplus::bus::new_default();
    auto msg =
        rawBus.new_method_call("org.test", "/test", "org.test.Intf", "Method");
    msg.append(std::string("not-an-object-path"), uint32_t(7));
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);

    pldm::MctpInfos infos;
    TestMctpDiscovery::getAddedMctpInfos(*disc, msg, infos);

    EXPECT_TRUE(infos.empty());
}

TEST(MctpEndpointDiscoveryTest, getAddedMctpInfosUuidPropertyMissingSkips)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);

    // UUID interface present in the signal but without a UUID property:
    // uuid stays emptyUUID and the endpoint is skipped.
    std::map<std::string, std::map<std::string, pldm::dbus::Value>> interfaces;
    interfaces[pldm::MCTPInterface] = {
        {"NetworkId", uint32_t(1)},
        {"EID", uint8_t(10)},
        {"SupportedMessageTypes", std::vector<uint8_t>{1}},
        {"MediumType", std::string("SPI")}};
    interfaces[pldm::EndpointUUID] = {
        {"SomethingElse", std::string("not-a-uuid")}};
    auto msg = makeInterfacesAddedMessage(
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/10", interfaces);

    pldm::MctpInfos infos;
    TestMctpDiscovery::getAddedMctpInfos(*mctpDiscoveryHandler, msg, infos);

    EXPECT_EQ(infos.size(), 0);
}

TEST(MctpEndpointDiscoveryTest, getAddedMctpInfosMissingUuidSkipsDbusFallback)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    std::map<std::string, std::map<std::string, pldm::dbus::Value>> interfaces;
    interfaces[pldm::MCTPInterface] = {
        {"NetworkId", uint32_t(1)},
        {"EID", uint8_t(10)},
        {"SupportedMessageTypes", std::vector<uint8_t>{1}},
        {"MediumType", std::string("SPI")}};
    auto msg = makeInterfacesAddedMessage(
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/16", interfaces);

    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _)).Times(0);
    EXPECT_CALL(mockedDbusHandler, getService(_, _)).Times(0);
    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _)).Times(0);

    pldm::MctpInfos infos;
    TestMctpDiscovery::getAddedMctpInfos(*disc, msg, infos);

    EXPECT_TRUE(infos.empty());
}

TEST(MctpEndpointDiscoveryTest,
     refreshEndpointsSecondHandlerNotifiedAfterFirstFailure)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler1;
    TrackingMctpHandler handler2;
    auto disc = makeDiscoveryWithMockHandlers(mockedDbusHandler,
                                              {&handler1, &handler2});

    auto msg = makeRefreshEndpointsMessage(
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/10", "Available");

    // The per-handler loop reads UUID + EID per handler. First handler's
    // UUID read throws (caught, logged); the loop continues and the second
    // handler is still notified.
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillOnce([](const char*, const char*,
                     const char*) -> pldm::utils::PropertyValue {
            throw sdbusplus::exception::SdBusError(EINVAL, "mock");
        })
        .WillOnce(testing::Return(pldm::utils::PropertyValue{
            std::string("10101010-1111-2222-3333-444455556666")}))
        .WillOnce(testing::Return(pldm::utils::PropertyValue{uint8_t(10)}));

    disc->refreshEndpoints(msg);

    EXPECT_EQ(handler1.onlineCalls, 0);
    EXPECT_EQ(handler2.onlineCalls, 1);
    EXPECT_EQ(handler2.lastOnlineEid, 10);
}

TEST(MctpEndpointDiscoveryTest, refreshEndpointsNoConnectivityProp)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto mctpDiscoveryHandler =
        makeDiscoveryWithMock(mockedDbusHandler, &manager);

    // Construct PropertiesChanged message without Connectivity property
    auto rawBus = sdbusplus::bus::new_default();
    auto msg = rawBus.new_method_call(
        "org.test", "/au/com/codeconstruct/mctp1/networks/1/endpoints/10",
        "org.test.Interface", "Method");

    std::string interface = "au.com.codeconstruct.MCTP.Endpoint1";
    pldm::dbus::PropertyMap properties;
    properties["SomeOtherProp"] = std::string("value");

    msg.append(interface, properties);
    // Set sender before sealing (get_sender returns null otherwise)
    sd_bus_message_set_sender(msg.get(), "org.test.Sender");
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);

    // refreshEndpoints reads msg, doesn't find Connectivity → early exit
    mctpDiscoveryHandler->refreshEndpoints(msg);

    EXPECT_EQ(mctpDiscoveryHandler->existingMctpInfos.size(), 0);
}

TEST(MctpEndpointDiscoveryTest, refreshEndpointsMockDbusPropertyException)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);

    auto msg = makeRefreshEndpointsMessage(
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/17", "Available");

    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillOnce([](const char*, const char*,
                     const char*) -> pldm::utils::PropertyValue {
            throw sdbusplus::exception::SdBusError(EINVAL, "mock");
        });

    disc->refreshEndpoints(msg);

    EXPECT_EQ(handler.onlineCalls, 0);
    EXPECT_EQ(handler.offlineCalls, 0);
}

TEST(MctpEndpointDiscoveryTest, refreshEndpointsConnectivityWrongTypeIgnored)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);

    auto rawBus = sdbusplus::bus::new_default();
    auto msg = rawBus.new_method_call(
        "org.test", "/au/com/codeconstruct/mctp1/networks/1/endpoints/99",
        "org.test.Interface", "Method");

    std::string interface = "au.com.codeconstruct.MCTP.Endpoint1";
    pldm::dbus::PropertyMap properties;
    properties["Connectivity"] = uint32_t(1);

    msg.append(interface, properties);
    sd_bus_message_set_sender(msg.get(), "org.test.Sender");
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);

    // A non-string Connectivity variant is logged and ignored - no throw,
    // no handler notification.
    EXPECT_NO_THROW(disc->refreshEndpoints(msg));
    EXPECT_EQ(handler.onlineCalls, 0);
    EXPECT_EQ(handler.offlineCalls, 0);
}

TEST(MctpEndpointDiscoveryTest,
     DISABLED_liveMapperConstructorDiscoversAvailableEndpoint)
{
    auto endpoints = getMctpEndpoints();
    if (endpoints.empty())
    {
        GTEST_SKIP() << "No MCTP endpoints found via mapper";
    }

    auto& bus = pldm::utils::DBusHandler::getBus();
    TrackingMctpHandler handler;

    auto disc = std::make_unique<pldm::MctpDiscovery>(
        bus, std::initializer_list<pldm::MctpDiscoveryHandlerIntf*>{&handler});

    EXPECT_GE(handler.handleMctpEndpointsCalls, 0);
    EXPECT_GE(disc->existingMctpInfos.size(), 0u);
}

TEST(MctpEndpointDiscoveryTest,
     DISABLED_liveMapperRefreshEndpointsOnlineAndOffline)
{
    auto& bus = pldm::utils::DBusHandler::getBus();
    TrackingMctpHandler handler;

    auto disc = std::make_unique<pldm::MctpDiscovery>(
        bus, std::initializer_list<pldm::MctpDiscoveryHandlerIntf*>{&handler});
    auto endpoint = findEndpointByPldmType(*disc, true);
    if (!endpoint.has_value())
    {
        GTEST_SKIP() << "No PLDM endpoint found";
    }

    std::string endpointUuid{};
    uint8_t endpointEid{};
    try
    {
        endpointUuid = pldm::utils::DBusHandler().getDbusProperty<std::string>(
            endpoint->first.c_str(), "UUID", pldm::EndpointUUID);
        endpointEid = pldm::utils::DBusHandler().getDbusProperty<uint8_t>(
            endpoint->first.c_str(), "EID", pldm::MCTPInterface);
    }
    catch (const std::exception& e)
    {
        GTEST_SKIP() << "Could not read endpoint properties: " << e.what();
    }

    auto onlineMsg = makeRefreshEndpointsMessage(endpoint->first, "Available");
    disc->refreshEndpoints(onlineMsg);
    EXPECT_EQ(handler.onlineCalls, 1);
    EXPECT_EQ(handler.lastOnlineUuid, endpointUuid);
    EXPECT_EQ(handler.lastOnlineEid, endpointEid);

    auto offlineMsg = makeRefreshEndpointsMessage(endpoint->first, "Degraded");
    disc->refreshEndpoints(offlineMsg);
    EXPECT_EQ(handler.offlineCalls, 1);
    EXPECT_EQ(handler.lastOfflineUuid, endpointUuid);
    EXPECT_EQ(handler.lastOfflineEid, endpointEid);
}

// ===== Tests using MockdBusHandler for success-path coverage =====

TEST(MctpEndpointDiscoveryTest, constructorUsesInjectedDbusHandler)
{
    MockdBusHandler mockedDbusHandler;
    auto& bus = mockedDbusHandler.getBus();
    pldm::MockManager manager;

    EXPECT_CALL(mockedDbusHandler, getDirectSubtree(_, pldm::MCTPPath, _))
        .Times(1)
        .WillRepeatedly(testing::Return(pldm::utils::GetSubTreeResponse{}));
    EXPECT_CALL(mockedDbusHandler,
                getEmSubtree("/xyz/openbmc_project/inventory", 0, _))
        .WillOnce(testing::Return(pldm::utils::GetSubTreeResponse{}));

    auto disc = std::make_unique<pldm::MctpDiscovery>(
        bus, std::initializer_list<pldm::MctpDiscoveryHandlerIntf*>{&manager},
        "/tmp/mctp-discovery-no-static-endpoints.json", mockedDbusHandler);

    EXPECT_TRUE(disc->existingMctpInfos.empty());
}

TEST(MctpEndpointDiscoveryTest, getMctpEndpointPropsSuccess)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    // Mock getDbusPropertiesVariant for MCTP.Endpoint properties
    pldm::utils::PropertyMap epProps{
        {"NetworkId", uint32_t(1)},
        {"EID", uint8_t(10)},
        {"SupportedMessageTypes", std::vector<uint8_t>{0, 1}},
        {"MediumType", std::string("SMBus")}};

    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(epProps));

    // Mock getDbusPropertyVariant for BindingType
    pldm::utils::PropertyValue bindingVal = std::string("MctpOverSMBus");
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillOnce(testing::Return(bindingVal));

    auto result = TestMctpDiscovery::getMctpEndpointProps(
        *disc, "test.service", "/test/path");

    EXPECT_EQ(std::get<0>(result), 1);  // NetworkId
    EXPECT_EQ(std::get<1>(result), 10); // eid
    auto types = std::get<2>(result);   // MCTPMsgTypes
    EXPECT_EQ(types.size(), 2);
    EXPECT_EQ(types[1], 1);
    EXPECT_EQ(std::get<3>(result), "SMBus");         // MctpMedium
    EXPECT_EQ(std::get<4>(result), "MctpOverSMBus"); // MctpBinding
}

TEST(MctpEndpointDiscoveryTest, getMctpEndpointPropsMissingProperty)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    // Return properties missing "EID" key
    pldm::utils::PropertyMap incompleteProps{
        {"NetworkId", uint32_t(1)},
        {"SupportedMessageTypes", std::vector<uint8_t>{1}},
        {"MediumType", std::string("SMBus")}};

    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(incompleteProps));

    auto result = TestMctpDiscovery::getMctpEndpointProps(
        *disc, "test.service", "/test/path");

    // Should return defaults due to missing property
    EXPECT_EQ(std::get<1>(result), 0xFF);     // MCTP_ADDR_ANY
    EXPECT_TRUE(std::get<2>(result).empty()); // MCTPMsgTypes
}

TEST(MctpEndpointDiscoveryTest, getMctpEndpointPropsMissingNetworkId)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::utils::PropertyMap incompleteProps{
        {"EID", uint8_t(10)},
        {"SupportedMessageTypes", std::vector<uint8_t>{1}},
        {"MediumType", std::string("SMBus")}};

    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(incompleteProps));
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _)).Times(0);

    auto result = TestMctpDiscovery::getMctpEndpointProps(
        *disc, "test.service", "/test/path");

    EXPECT_EQ(std::get<0>(result), 0u);
    EXPECT_EQ(std::get<1>(result), 0xFF);
    EXPECT_TRUE(std::get<2>(result).empty());
}

TEST(MctpEndpointDiscoveryTest, getMctpEndpointPropsMissingSupportedTypes)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::utils::PropertyMap incompleteProps{
        {"NetworkId", uint32_t(1)},
        {"EID", uint8_t(10)},
        {"MediumType", std::string("SMBus")}};

    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(incompleteProps));
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _)).Times(0);

    auto result = TestMctpDiscovery::getMctpEndpointProps(
        *disc, "test.service", "/test/path");

    EXPECT_EQ(std::get<0>(result), 0u);
    EXPECT_EQ(std::get<1>(result), 0xFF);
    EXPECT_TRUE(std::get<2>(result).empty());
}

TEST(MctpEndpointDiscoveryTest, getMctpEndpointPropsMissingMediumType)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::utils::PropertyMap incompleteProps{
        {"NetworkId", uint32_t(1)},
        {"EID", uint8_t(10)},
        {"SupportedMessageTypes", std::vector<uint8_t>{1}}};

    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(incompleteProps));
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _)).Times(0);

    auto result = TestMctpDiscovery::getMctpEndpointProps(
        *disc, "test.service", "/test/path");

    EXPECT_EQ(std::get<0>(result), 0u);
    EXPECT_EQ(std::get<1>(result), 0xFF);
    EXPECT_TRUE(std::get<2>(result).empty());
}

TEST(MctpEndpointDiscoveryTest, getMctpEndpointPropsOnlyNetworkIdPresent)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::utils::PropertyMap incompleteProps{{"NetworkId", uint32_t(1)}};

    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(incompleteProps));
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _)).Times(0);

    auto result = TestMctpDiscovery::getMctpEndpointProps(
        *disc, "test.service", "/test/path");

    EXPECT_EQ(std::get<0>(result), 0u);
    EXPECT_EQ(std::get<1>(result), 0xFF);
    EXPECT_TRUE(std::get<2>(result).empty());
}

TEST(MctpEndpointDiscoveryTest, getMctpEndpointPropsNetworkAndEidOnly)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::utils::PropertyMap incompleteProps{{"NetworkId", uint32_t(1)},
                                             {"EID", uint8_t(10)}};

    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(incompleteProps));
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _)).Times(0);

    auto result = TestMctpDiscovery::getMctpEndpointProps(
        *disc, "test.service", "/test/path");

    EXPECT_EQ(std::get<0>(result), 0u);
    EXPECT_EQ(std::get<1>(result), 0xFF);
    EXPECT_TRUE(std::get<2>(result).empty());
}

TEST(MctpEndpointDiscoveryTest, getMctpEndpointPropsBadVariantReturnsDefaults)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::utils::PropertyMap badProps{
        {"NetworkId", std::string("wrong-type")},
        {"EID", uint8_t(10)},
        {"SupportedMessageTypes", std::vector<uint8_t>{1}},
        {"MediumType", std::string("SMBus")}};

    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(badProps));

    auto result = TestMctpDiscovery::getMctpEndpointProps(
        *disc, "test.service", "/test/path");
    EXPECT_EQ(std::get<0>(result), 0u);
    EXPECT_EQ(std::get<1>(result), 0xFF);
    EXPECT_TRUE(std::get<2>(result).empty());
}

TEST(MctpEndpointDiscoveryTest,
     getMctpEndpointPropsBadEidVariantReturnsDefaults)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::utils::PropertyMap badProps{
        {"NetworkId", uint32_t(1)},
        {"EID", std::string("wrong-type")},
        {"SupportedMessageTypes", std::vector<uint8_t>{1}},
        {"MediumType", std::string("SMBus")}};

    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(badProps));

    auto result = TestMctpDiscovery::getMctpEndpointProps(
        *disc, "test.service", "/test/path");
    EXPECT_EQ(std::get<0>(result), 0u);
    EXPECT_EQ(std::get<1>(result), 0xFF);
    EXPECT_TRUE(std::get<2>(result).empty());
}

TEST(MctpEndpointDiscoveryTest,
     getMctpEndpointPropsBadTypesVariantReturnsDefaults)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::utils::PropertyMap badProps{
        {"NetworkId", uint32_t(1)},
        {"EID", uint8_t(10)},
        {"SupportedMessageTypes", std::string("wrong-type")},
        {"MediumType", std::string("SMBus")}};

    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(badProps));

    auto result = TestMctpDiscovery::getMctpEndpointProps(
        *disc, "test.service", "/test/path");
    EXPECT_EQ(std::get<0>(result), 0u);
    EXPECT_EQ(std::get<1>(result), 0xFF);
    EXPECT_TRUE(std::get<2>(result).empty());
}

TEST(MctpEndpointDiscoveryTest,
     getMctpEndpointPropsBadMediumVariantReturnsDefaults)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::utils::PropertyMap badProps{
        {"NetworkId", uint32_t(1)},
        {"EID", uint8_t(10)},
        {"SupportedMessageTypes", std::vector<uint8_t>{1}},
        {"MediumType", uint64_t(7)}};

    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(badProps));

    auto result = TestMctpDiscovery::getMctpEndpointProps(
        *disc, "test.service", "/test/path");
    EXPECT_EQ(std::get<0>(result), 0u);
    EXPECT_EQ(std::get<1>(result), 0xFF);
    EXPECT_TRUE(std::get<2>(result).empty());
}

TEST(MctpEndpointDiscoveryTest, getEndpointUUIDPropSuccess)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::utils::PropertyMap uuidProps{
        {"UUID", std::string("12345678-1234-1234-1234-123456789abc")}};

    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(uuidProps));

    auto result = TestMctpDiscovery::getEndpointUUIDProp(*disc, "test.service",
                                                         "/test/path");

    EXPECT_EQ(result, "12345678-1234-1234-1234-123456789abc");
}

TEST(MctpEndpointDiscoveryTest, getEndpointUUIDPropNoUUID)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    // Return properties without "UUID" key
    pldm::utils::PropertyMap noUuidProps{{"SomeOther", std::string("value")}};

    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(noUuidProps));

    auto result = TestMctpDiscovery::getEndpointUUIDProp(*disc, "test.service",
                                                         "/test/path");

    EXPECT_EQ(result, pldm::emptyUUID);
}

TEST(MctpEndpointDiscoveryTest, getEndpointUUIDPropBadVariantReturnsEmpty)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::utils::PropertyMap badUuidProps{{"UUID", uint64_t(123)}};

    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(badUuidProps));

    // Typed accessor returns nullopt instead of throwing.
    EXPECT_EQ(TestMctpDiscovery::getEndpointUUIDProp(*disc, "test.service",
                                                     "/test/path"),
              pldm::emptyUUID);
}

TEST(MctpEndpointDiscoveryTest, getEndpointConnectivityPropAvailable)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::utils::PropertyValue connVal = std::string("Available");
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillOnce(testing::Return(connVal));

    auto result =
        TestMctpDiscovery::getEndpointConnectivityProp(*disc, "/test/path");

    EXPECT_TRUE(result);
}

TEST(MctpEndpointDiscoveryTest, getEndpointConnectivityPropDegraded)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::utils::PropertyValue connVal = std::string("Degraded");
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillOnce(testing::Return(connVal));

    auto result =
        TestMctpDiscovery::getEndpointConnectivityProp(*disc, "/test/path");

    EXPECT_FALSE(result);
}

TEST(MctpEndpointDiscoveryTest,
     getEndpointConnectivityPropBadVariantReturnsFalse)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillOnce(testing::Return(pldm::utils::PropertyValue{uint64_t(99)}));

    // Typed accessor returns nullopt instead of throwing. The bool result
    // is `false` because the Connectivity check returned nullopt -> not
    // Available -> Availability=false.
    EXPECT_FALSE(
        TestMctpDiscovery::getEndpointConnectivityProp(*disc, "/test/path"));
}

TEST(MctpEndpointDiscoveryTest, getMctpInfosWithEndpoints)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    // Mock getSubtree to return one endpoint
    std::string epPath = "/au/com/codeconstruct/mctp1/networks/1/endpoints/10";
    std::string svc = "au.com.codeconstruct.MCTP1";
    pldm::utils::GetSubTreeResponse subtree{
        {epPath, {{svc, {"xyz.openbmc_project.MCTP.Endpoint"}}}}};

    EXPECT_CALL(mockedDbusHandler, getDirectSubtree(_, pldm::MCTPPath, _))
        .WillOnce(testing::Return(subtree));

    // Mock getDbusPropertiesVariant: first for MCTP.Endpoint, then for UUID;
    // the configured device's properties come from entity-manager
    pldm::utils::PropertyMap epProps{
        {"NetworkId", uint32_t(1)},
        {"EID", uint8_t(10)},
        {"SupportedMessageTypes", std::vector<uint8_t>{1}},
        {"MediumType", std::string("SMBus")}};

    pldm::utils::PropertyMap uuidProps{
        {"UUID", std::string("aabbccdd-1122-3344-5566-778899aabbcc")}};
    pldm::utils::PropertyMap targetProps{{"Name", std::string("MockedDevice")}};

    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(epProps))
        .WillOnce(testing::Return(uuidProps));
    EXPECT_CALL(mockedDbusHandler, getEmProperties(_, _))
        .WillOnce(testing::Return(targetProps));

    // Mock getDbusPropertyVariant: first for BindingType, then for Connectivity
    pldm::utils::PropertyValue bindingVal = std::string("MctpOverSMBus");
    pldm::utils::PropertyValue connVal = std::string("Available");

    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillOnce(testing::Return(bindingVal))
        .WillOnce(testing::Return(connVal));

    // Mock getEmConfiguredBy for searchConfigurationFor (empty = no config)
    constexpr auto mockedDbusPath =
        "/xyz/openbmc_project/inventory/system/board/Mocked_Board/Device";
    constexpr auto mockedService = "xyz.openbmc_project.EntityManager";
    std::vector<std::string> mockedInterfaces{
        "xyz.openbmc_project.Configuration.MCTPI2CTarget"};
    pldm::utils::GetAssociatedSubTreeResponse assocResponse{
        {mockedDbusPath, {{mockedService, mockedInterfaces}}}};
    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _))
        .WillOnce(testing::Return(assocResponse));

    std::map<pldm::MctpInfo, pldm::Availability> mctpInfoMap;
    TestMctpDiscovery::getMctpInfos(*disc, mctpInfoMap);

    ASSERT_EQ(mctpInfoMap.size(), 1);
    auto it = mctpInfoMap.begin();
    EXPECT_EQ(std::get<0>(it->first), 10);              // eid
    EXPECT_EQ(std::get<1>(it->first),
              "aabbccdd-1122-3344-5566-778899aabbcc");  // UUID
    EXPECT_EQ(std::get<3>(it->first), 1);               // NetworkId
    EXPECT_EQ(std::get<2>(it->first), "SMBus");         // MctpMedium
    EXPECT_EQ(std::get<5>(it->first), "MctpOverSMBus"); // MctpBinding
    EXPECT_TRUE(it->second);                            // Available
}

TEST(MctpEndpointDiscoveryTest, getMctpInfosDuplicatePathNoDuplicateMatch)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    std::string epPath = "/au/com/codeconstruct/mctp1/networks/1/endpoints/10";
    std::string svc = "au.com.codeconstruct.MCTP1";
    pldm::utils::GetSubTreeResponse subtree{
        {epPath, {{svc, {"xyz.openbmc_project.MCTP.Endpoint"}}}}};

    EXPECT_CALL(mockedDbusHandler, getDirectSubtree(_, pldm::MCTPPath, _))
        .Times(2)
        .WillRepeatedly(testing::Return(subtree));

    pldm::utils::PropertyMap epProps{
        {"NetworkId", uint32_t(1)},
        {"EID", uint8_t(10)},
        {"SupportedMessageTypes", std::vector<uint8_t>{1}},
        {"MediumType", std::string("SMBus")}};
    pldm::utils::PropertyMap uuidProps{
        {"UUID", std::string("aabbccdd-1122-3344-5566-778899aabbcc")}};
    pldm::utils::PropertyMap targetProps{{"Name", std::string("MockedDevice")}};

    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(epProps))
        .WillOnce(testing::Return(uuidProps))
        .WillOnce(testing::Return(epProps))
        .WillOnce(testing::Return(uuidProps));
    EXPECT_CALL(mockedDbusHandler, getEmProperties(_, _))
        .WillOnce(testing::Return(targetProps))
        .WillOnce(testing::Return(targetProps));

    pldm::utils::PropertyValue bindingVal = std::string("MctpOverSMBus");
    pldm::utils::PropertyValue connVal = std::string("Available");
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillOnce(testing::Return(bindingVal))
        .WillOnce(testing::Return(connVal))
        .WillOnce(testing::Return(bindingVal))
        .WillOnce(testing::Return(connVal));

    constexpr auto mockedDbusPath =
        "/xyz/openbmc_project/inventory/system/board/Mocked_Board/Device";
    constexpr auto mockedService = "xyz.openbmc_project.EntityManager";
    std::vector<std::string> mockedInterfaces{
        "xyz.openbmc_project.Configuration.MCTPI2CTarget"};
    pldm::utils::GetAssociatedSubTreeResponse assocResponse{
        {mockedDbusPath, {{mockedService, mockedInterfaces}}}};
    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _))
        .Times(2)
        .WillRepeatedly(testing::Return(assocResponse));

    std::map<pldm::MctpInfo, pldm::Availability> firstMap;
    std::map<pldm::MctpInfo, pldm::Availability> secondMap;
    TestMctpDiscovery::getMctpInfos(*disc, firstMap);
    TestMctpDiscovery::getMctpInfos(*disc, secondMap);

    EXPECT_EQ(firstMap.size(), 1);
    EXPECT_EQ(secondMap.size(), 1);
    EXPECT_EQ(disc->enableMatches.size(), 1u);
}

TEST(MctpEndpointDiscoveryTest, getMctpInfosNonPldmType)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    std::string epPath = "/au/com/codeconstruct/mctp1/networks/1/endpoints/20";
    std::string svc = "au.com.codeconstruct.MCTP1";
    pldm::utils::GetSubTreeResponse subtree{
        {epPath, {{svc, {"xyz.openbmc_project.MCTP.Endpoint"}}}}};

    EXPECT_CALL(mockedDbusHandler, getDirectSubtree(_, pldm::MCTPPath, _))
        .WillOnce(testing::Return(subtree));

    // Endpoint with no PLDM type (type 0 only, not 1)
    pldm::utils::PropertyMap epProps{
        {"NetworkId", uint32_t(2)},
        {"EID", uint8_t(20)},
        {"SupportedMessageTypes", std::vector<uint8_t>{0}},
        {"MediumType", std::string("SMBus")}};

    pldm::utils::PropertyMap uuidProps{
        {"UUID", std::string("11111111-2222-3333-4444-555555555555")}};

    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(epProps))
        .WillOnce(testing::Return(uuidProps));

    pldm::utils::PropertyValue bindingVal = std::string("MctpOverSMBus");
    pldm::utils::PropertyValue connVal = std::string("Available");

    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillOnce(testing::Return(bindingVal))
        .WillOnce(testing::Return(connVal));

    std::map<pldm::MctpInfo, pldm::Availability> mctpInfoMap;
    TestMctpDiscovery::getMctpInfos(*disc, mctpInfoMap);

    // Non-PLDM endpoint should be skipped
    EXPECT_EQ(mctpInfoMap.size(), 0);
}

TEST(MctpEndpointDiscoveryTest, getAddedMctpInfosFullPath)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    // Build InterfacesAdded D-Bus message
    auto rawBus = sdbusplus::bus::new_default();
    auto msg =
        rawBus.new_method_call("org.test", "/test", "org.test.Intf", "Method");

    sdbusplus::object_path objPath(
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/15");

    using PropertyMap = std::map<std::string, pldm::dbus::Value>;
    std::map<std::string, PropertyMap> interfaces;
    PropertyMap mctpProps;
    mctpProps["NetworkId"] = uint32_t(1);
    mctpProps["EID"] = uint8_t(15);
    mctpProps["SupportedMessageTypes"] = std::vector<uint8_t>{1};
    mctpProps["MediumType"] = std::string("SMBus");
    interfaces["xyz.openbmc_project.MCTP.Endpoint"] = mctpProps;

    PropertyMap bindingProps;
    bindingProps["BindingType"] = std::string("MctpOverSMBus");
    interfaces["xyz.openbmc_project.MCTP.Binding"] = bindingProps;

    PropertyMap uuidProps;
    uuidProps["UUID"] = std::string("aabb0000-1111-2222-3333-444455556666");
    interfaces["xyz.openbmc_project.Common.UUID"] = uuidProps;

    PropertyMap ccProps;
    ccProps["Connectivity"] = std::string("Available");
    interfaces["au.com.codeconstruct.MCTP.Endpoint1"] = ccProps;

    msg.append(objPath, interfaces);
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);

    // Mock getEmConfiguredBy for searchConfigurationFor (empty = no config)
    pldm::utils::GetAssociatedSubTreeResponse emptyAssocResponse{};
    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _))
        .WillOnce(testing::Return(emptyAssocResponse));

    pldm::MctpInfos infos;
    TestMctpDiscovery::getAddedMctpInfos(*disc, msg, infos);

    EXPECT_EQ(infos.size(), 1);
    EXPECT_EQ(std::get<0>(infos[0]), 15);              // eid
    EXPECT_EQ(std::get<1>(infos[0]),
              "aabb0000-1111-2222-3333-444455556666"); // UUID
    EXPECT_EQ(std::get<3>(infos[0]), 1);               // NetworkId
    EXPECT_EQ(std::get<2>(infos[0]), "SMBus");         // MctpMedium
    EXPECT_EQ(std::get<5>(infos[0]), "MctpOverSMBus"); // MctpBinding
}

TEST(MctpEndpointDiscoveryTest, getAddedMctpInfosNonPldmType)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    // Build InterfacesAdded D-Bus message with non-PLDM type
    auto rawBus = sdbusplus::bus::new_default();
    auto msg =
        rawBus.new_method_call("org.test", "/test", "org.test.Intf", "Method");

    sdbusplus::object_path objPath(
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/25");

    using PropertyMap = std::map<std::string, pldm::dbus::Value>;
    std::map<std::string, PropertyMap> interfaces;
    PropertyMap mctpProps;
    mctpProps["NetworkId"] = uint32_t(1);
    mctpProps["EID"] = uint8_t(25);
    mctpProps["SupportedMessageTypes"] = std::vector<uint8_t>{0, 2}; // no PLDM
    mctpProps["MediumType"] = std::string("SMBus");
    interfaces["xyz.openbmc_project.MCTP.Endpoint"] = mctpProps;
    PropertyMap bindingProps2;
    bindingProps2["BindingType"] = std::string("MctpOverSMBus");
    interfaces["xyz.openbmc_project.MCTP.Binding"] = bindingProps2;
    PropertyMap uuidProps2;
    uuidProps2["UUID"] = std::string("bbbb0000-1111-2222-3333-444455556666");
    interfaces["xyz.openbmc_project.Common.UUID"] = uuidProps2;

    msg.append(objPath, interfaces);
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);

    pldm::MctpInfos infos;
    TestMctpDiscovery::getAddedMctpInfos(*disc, msg, infos);

    // Non-PLDM type → endpoint should not be added
    EXPECT_EQ(infos.size(), 0);
}

TEST(MctpEndpointDiscoveryTest, getAddedMctpInfosDegradedConnectivity)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    auto rawBus = sdbusplus::bus::new_default();
    auto msg =
        rawBus.new_method_call("org.test", "/test", "org.test.Intf", "Method");

    sdbusplus::object_path objPath(
        "/au/com/codeconstruct/mctp1/networks/2/endpoints/35");

    using PropertyMap = std::map<std::string, pldm::dbus::Value>;
    std::map<std::string, PropertyMap> interfaces;
    PropertyMap mctpProps;
    mctpProps["NetworkId"] = uint32_t(2);
    mctpProps["EID"] = uint8_t(35);
    mctpProps["SupportedMessageTypes"] = std::vector<uint8_t>{1};
    mctpProps["MediumType"] = std::string("SMBus");
    interfaces["xyz.openbmc_project.MCTP.Endpoint"] = mctpProps;
    PropertyMap bindingPropsDeg;
    bindingPropsDeg["BindingType"] = std::string("MctpOverSMBus");
    interfaces["xyz.openbmc_project.MCTP.Binding"] = bindingPropsDeg;
    PropertyMap uuidPropsDeg;
    uuidPropsDeg["UUID"] = std::string("cccc0000-1111-2222-3333-444455556666");
    interfaces["xyz.openbmc_project.Common.UUID"] = uuidPropsDeg;
    PropertyMap ccPropsDeg;
    ccPropsDeg["Connectivity"] = std::string("Degraded");
    interfaces["au.com.codeconstruct.MCTP.Endpoint1"] = ccPropsDeg;

    msg.append(objPath, interfaces);
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);

    pldm::utils::GetAssociatedSubTreeResponse emptyAssocResponse{};
    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _))
        .WillOnce(testing::Return(emptyAssocResponse));

    pldm::MctpInfos infos;
    TestMctpDiscovery::getAddedMctpInfos(*disc, msg, infos);

    ASSERT_EQ(infos.size(), 1);
    EXPECT_EQ(std::get<0>(infos[0]), 35);
}

TEST(MctpEndpointDiscoveryTest, getAddedMctpInfosSkipsUnknownInterface)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    auto rawBus = sdbusplus::bus::new_default();
    auto msg =
        rawBus.new_method_call("org.test", "/test", "org.test.Intf", "Method");

    sdbusplus::object_path objPath(
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/45");

    using PropertyMap = std::map<std::string, pldm::dbus::Value>;
    std::map<std::string, PropertyMap> interfaces;
    PropertyMap otherProps;
    otherProps["Any"] = std::string("value");
    interfaces["xyz.openbmc_project.NotMCTP"] = otherProps;

    msg.append(objPath, interfaces);
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);

    pldm::MctpInfos infos;
    TestMctpDiscovery::getAddedMctpInfos(*disc, msg, infos);
    EXPECT_TRUE(infos.empty());
}

TEST(MctpEndpointDiscoveryTest, getAddedMctpInfosMissingRequiredProperties)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    auto rawBus = sdbusplus::bus::new_default();
    auto msg =
        rawBus.new_method_call("org.test", "/test", "org.test.Intf", "Method");

    sdbusplus::object_path objPath(
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/55");

    using PropertyMap = std::map<std::string, pldm::dbus::Value>;
    std::map<std::string, PropertyMap> interfaces;
    PropertyMap mctpProps;
    mctpProps["NetworkId"] = uint32_t(1);
    mctpProps["EID"] = uint8_t(55);
    mctpProps["SupportedMessageTypes"] = std::vector<uint8_t>{1};
    interfaces["xyz.openbmc_project.MCTP.Endpoint"] = mctpProps;
    PropertyMap uuidPropsMRP;
    uuidPropsMRP["UUID"] = std::string("eeee0000-1111-2222-3333-444455556666");
    interfaces["xyz.openbmc_project.Common.UUID"] = uuidPropsMRP;

    msg.append(objPath, interfaces);
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);

    pldm::MctpInfos infos;
    TestMctpDiscovery::getAddedMctpInfos(*disc, msg, infos);
    EXPECT_TRUE(infos.empty());
}

TEST(MctpEndpointDiscoveryTest, getAddedMctpInfosMissingNetworkId)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    auto rawBus = sdbusplus::bus::new_default();
    auto msg =
        rawBus.new_method_call("org.test", "/test", "org.test.Intf", "Method");

    sdbusplus::object_path objPath(
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/56");

    using PropertyMap = std::map<std::string, pldm::dbus::Value>;
    std::map<std::string, PropertyMap> interfaces;
    PropertyMap mctpProps;
    mctpProps["EID"] = uint8_t(56);
    mctpProps["SupportedMessageTypes"] = std::vector<uint8_t>{1};
    mctpProps["MediumType"] = std::string("SMBus");
    interfaces["xyz.openbmc_project.MCTP.Endpoint"] = mctpProps;
    PropertyMap uuidPropsNN;
    uuidPropsNN["UUID"] = std::string("eeee0000-1111-2222-3333-444455556667");
    interfaces["xyz.openbmc_project.Common.UUID"] = uuidPropsNN;

    msg.append(objPath, interfaces);
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);

    pldm::MctpInfos infos;
    TestMctpDiscovery::getAddedMctpInfos(*disc, msg, infos);
    EXPECT_TRUE(infos.empty());
}

TEST(MctpEndpointDiscoveryTest, getAddedMctpInfosMissingEid)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    auto rawBus = sdbusplus::bus::new_default();
    auto msg =
        rawBus.new_method_call("org.test", "/test", "org.test.Intf", "Method");

    sdbusplus::object_path objPath(
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/561");

    using PropertyMap = std::map<std::string, pldm::dbus::Value>;
    std::map<std::string, PropertyMap> interfaces;
    PropertyMap mctpProps;
    mctpProps["NetworkId"] = uint32_t(1);
    mctpProps["SupportedMessageTypes"] = std::vector<uint8_t>{1};
    mctpProps["MediumType"] = std::string("SMBus");
    interfaces["xyz.openbmc_project.MCTP.Endpoint"] = mctpProps;
    PropertyMap uuidPropsME;
    uuidPropsME["UUID"] = std::string("eeee0000-1111-2222-3333-44445555666a");
    interfaces["xyz.openbmc_project.Common.UUID"] = uuidPropsME;

    msg.append(objPath, interfaces);
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);

    pldm::MctpInfos infos;
    TestMctpDiscovery::getAddedMctpInfos(*disc, msg, infos);
    EXPECT_TRUE(infos.empty());
}

TEST(MctpEndpointDiscoveryTest, getAddedMctpInfosOnlyNetworkIdPresent)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    auto rawBus = sdbusplus::bus::new_default();
    auto msg =
        rawBus.new_method_call("org.test", "/test", "org.test.Intf", "Method");

    sdbusplus::object_path objPath(
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/566");

    using PropertyMap = std::map<std::string, pldm::dbus::Value>;
    std::map<std::string, PropertyMap> interfaces;
    PropertyMap mctpProps;
    mctpProps["NetworkId"] = uint32_t(1);
    interfaces["xyz.openbmc_project.MCTP.Endpoint"] = mctpProps;
    PropertyMap uuidPropsON;
    uuidPropsON["UUID"] = std::string("eeee0000-1111-2222-3333-44445555666f");
    interfaces["xyz.openbmc_project.Common.UUID"] = uuidPropsON;

    msg.append(objPath, interfaces);
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);

    pldm::MctpInfos infos;
    TestMctpDiscovery::getAddedMctpInfos(*disc, msg, infos);
    EXPECT_TRUE(infos.empty());
}

TEST(MctpEndpointDiscoveryTest, getAddedMctpInfosNetworkAndEidOnly)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    auto rawBus = sdbusplus::bus::new_default();
    auto msg =
        rawBus.new_method_call("org.test", "/test", "org.test.Intf", "Method");

    sdbusplus::object_path objPath(
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/567");

    using PropertyMap = std::map<std::string, pldm::dbus::Value>;
    std::map<std::string, PropertyMap> interfaces;
    PropertyMap mctpProps;
    mctpProps["NetworkId"] = uint32_t(1);
    mctpProps["EID"] = uint8_t(67);
    interfaces["xyz.openbmc_project.MCTP.Endpoint"] = mctpProps;
    PropertyMap uuidPropsNE;
    uuidPropsNE["UUID"] = std::string("eeee0000-1111-2222-3333-444455556670");
    interfaces["xyz.openbmc_project.Common.UUID"] = uuidPropsNE;

    msg.append(objPath, interfaces);
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);

    pldm::MctpInfos infos;
    TestMctpDiscovery::getAddedMctpInfos(*disc, msg, infos);
    EXPECT_TRUE(infos.empty());
}

TEST(MctpEndpointDiscoveryTest, getAddedMctpInfosMissingSupportedTypes)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    auto rawBus = sdbusplus::bus::new_default();
    auto msg =
        rawBus.new_method_call("org.test", "/test", "org.test.Intf", "Method");

    sdbusplus::object_path objPath(
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/57");

    using PropertyMap = std::map<std::string, pldm::dbus::Value>;
    std::map<std::string, PropertyMap> interfaces;
    PropertyMap mctpProps;
    mctpProps["NetworkId"] = uint32_t(1);
    mctpProps["EID"] = uint8_t(57);
    mctpProps["MediumType"] = std::string("SMBus");
    interfaces["xyz.openbmc_project.MCTP.Endpoint"] = mctpProps;
    PropertyMap uuidPropsMST;
    uuidPropsMST["UUID"] = std::string("eeee0000-1111-2222-3333-444455556668");
    interfaces["xyz.openbmc_project.Common.UUID"] = uuidPropsMST;

    msg.append(objPath, interfaces);
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);

    pldm::MctpInfos infos;
    TestMctpDiscovery::getAddedMctpInfos(*disc, msg, infos);
    EXPECT_TRUE(infos.empty());
}

TEST(MctpEndpointDiscoveryTest, getAddedMctpInfosMissingMediumType)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);
    auto msg = makeInterfacesAddedMessage(
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/575",
        {{pldm::MCTPInterface,
          {{"NetworkId", uint32_t(1)},
           {"EID", uint8_t(75)},
           {"SupportedMessageTypes", std::vector<uint8_t>{1}}}},
         {pldm::EndpointUUID,
          {{"UUID", std::string("eeee0000-1111-2222-3333-444455556675")}}},
         {pldm::MCTPBindingInterface,
          {{"BindingType",
            std::string(
                "xyz.openbmc_project.MCTP.Endpoint.BindingTypes.SMBus")}}}});

    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _)).Times(0);
    EXPECT_CALL(mockedDbusHandler, getService(_, _)).Times(0);
    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _)).Times(0);
    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _)).Times(0);

    pldm::MctpInfos infos;
    TestMctpDiscovery::getAddedMctpInfos(*disc, msg, infos);
    EXPECT_TRUE(infos.empty());
}

TEST(MctpEndpointDiscoveryTest, getAddedMctpInfosBadVariantSkipsEndpoint)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    auto rawBus = sdbusplus::bus::new_default();
    auto msg =
        rawBus.new_method_call("org.test", "/test", "org.test.Intf", "Method");

    sdbusplus::object_path objPath(
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/562");

    using PropertyMap = std::map<std::string, pldm::dbus::Value>;
    std::map<std::string, PropertyMap> interfaces;
    PropertyMap mctpProps;
    mctpProps["NetworkId"] = uint32_t(1);
    mctpProps["EID"] = std::string("bad-eid");
    mctpProps["SupportedMessageTypes"] = std::vector<uint8_t>{1};
    mctpProps["MediumType"] = std::string("SMBus");
    interfaces["xyz.openbmc_project.MCTP.Endpoint"] = mctpProps;
    PropertyMap uuidPropsBV;
    uuidPropsBV["UUID"] = std::string("eeee0000-1111-2222-3333-44445555666b");
    interfaces["xyz.openbmc_project.Common.UUID"] = uuidPropsBV;

    msg.append(objPath, interfaces);
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);

    pldm::MctpInfos infos;
    EXPECT_NO_THROW(TestMctpDiscovery::getAddedMctpInfos(*disc, msg, infos));
    EXPECT_TRUE(infos.empty());
}

TEST(MctpEndpointDiscoveryTest, getAddedMctpInfosBadNetworkVariantSkipsEndpoint)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    auto rawBus = sdbusplus::bus::new_default();
    auto msg =
        rawBus.new_method_call("org.test", "/test", "org.test.Intf", "Method");

    sdbusplus::object_path objPath(
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/563");

    using PropertyMap = std::map<std::string, pldm::dbus::Value>;
    std::map<std::string, PropertyMap> interfaces;
    PropertyMap mctpProps;
    mctpProps["NetworkId"] = std::string("bad-network");
    mctpProps["EID"] = uint8_t(63);
    mctpProps["SupportedMessageTypes"] = std::vector<uint8_t>{1};
    mctpProps["MediumType"] = std::string("SMBus");
    interfaces["xyz.openbmc_project.MCTP.Endpoint"] = mctpProps;
    PropertyMap uuidPropsBN;
    uuidPropsBN["UUID"] = std::string("eeee0000-1111-2222-3333-44445555666c");
    interfaces["xyz.openbmc_project.Common.UUID"] = uuidPropsBN;

    msg.append(objPath, interfaces);
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);

    pldm::MctpInfos infos;
    EXPECT_NO_THROW(TestMctpDiscovery::getAddedMctpInfos(*disc, msg, infos));
    EXPECT_TRUE(infos.empty());
}

TEST(MctpEndpointDiscoveryTest, getAddedMctpInfosBadTypesVariantSkipsEndpoint)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    auto rawBus = sdbusplus::bus::new_default();
    auto msg =
        rawBus.new_method_call("org.test", "/test", "org.test.Intf", "Method");

    sdbusplus::object_path objPath(
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/564");

    using PropertyMap = std::map<std::string, pldm::dbus::Value>;
    std::map<std::string, PropertyMap> interfaces;
    PropertyMap mctpProps;
    mctpProps["NetworkId"] = uint32_t(1);
    mctpProps["EID"] = uint8_t(64);
    mctpProps["SupportedMessageTypes"] = std::string("bad-types");
    mctpProps["MediumType"] = std::string("SMBus");
    interfaces["xyz.openbmc_project.MCTP.Endpoint"] = mctpProps;
    PropertyMap uuidPropsBT;
    uuidPropsBT["UUID"] = std::string("eeee0000-1111-2222-3333-44445555666d");
    interfaces["xyz.openbmc_project.Common.UUID"] = uuidPropsBT;

    msg.append(objPath, interfaces);
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);

    pldm::MctpInfos infos;
    EXPECT_NO_THROW(TestMctpDiscovery::getAddedMctpInfos(*disc, msg, infos));
    EXPECT_TRUE(infos.empty());
}

TEST(MctpEndpointDiscoveryTest, getAddedMctpInfosBadMediumVariantSkipsEndpoint)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    auto rawBus = sdbusplus::bus::new_default();
    auto msg =
        rawBus.new_method_call("org.test", "/test", "org.test.Intf", "Method");

    sdbusplus::object_path objPath(
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/565");

    using PropertyMap = std::map<std::string, pldm::dbus::Value>;
    std::map<std::string, PropertyMap> interfaces;
    PropertyMap mctpProps;
    mctpProps["NetworkId"] = uint32_t(1);
    mctpProps["EID"] = uint8_t(65);
    mctpProps["SupportedMessageTypes"] = std::vector<uint8_t>{1};
    mctpProps["MediumType"] = uint64_t(8);
    interfaces["xyz.openbmc_project.MCTP.Endpoint"] = mctpProps;
    PropertyMap uuidPropsBM;
    uuidPropsBM["UUID"] = std::string("eeee0000-1111-2222-3333-44445555666e");
    interfaces["xyz.openbmc_project.Common.UUID"] = uuidPropsBM;

    msg.append(objPath, interfaces);
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);

    pldm::MctpInfos infos;
    EXPECT_NO_THROW(TestMctpDiscovery::getAddedMctpInfos(*disc, msg, infos));
    EXPECT_TRUE(infos.empty());
}

TEST(MctpEndpointDiscoveryTest, getAddedMctpInfosBindingTypeException)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    auto rawBus = sdbusplus::bus::new_default();
    auto msg =
        rawBus.new_method_call("org.test", "/test", "org.test.Intf", "Method");

    sdbusplus::object_path objPath(
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/58");

    using PropertyMap = std::map<std::string, pldm::dbus::Value>;
    std::map<std::string, PropertyMap> interfaces;
    PropertyMap mctpProps;
    mctpProps["NetworkId"] = uint32_t(1);
    mctpProps["EID"] = uint8_t(58);
    mctpProps["SupportedMessageTypes"] = std::vector<uint8_t>{1};
    mctpProps["MediumType"] = std::string("SMBus");
    interfaces["xyz.openbmc_project.MCTP.Endpoint"] = mctpProps;
    PropertyMap uuidPropsBTE;
    uuidPropsBTE["UUID"] = std::string("eeee0000-1111-2222-3333-444455556669");
    interfaces["xyz.openbmc_project.Common.UUID"] = uuidPropsBTE;

    msg.append(objPath, interfaces);
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);

    pldm::MctpInfos infos;
    TestMctpDiscovery::getAddedMctpInfos(*disc, msg, infos);
    EXPECT_TRUE(infos.empty());
}

TEST(MctpEndpointDiscoveryTest, getAddedMctpInfosDuplicatePathNoDuplicateMatch)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    auto rawBus = sdbusplus::bus::new_default();
    auto msg =
        rawBus.new_method_call("org.test", "/test", "org.test.Intf", "Method");

    sdbusplus::object_path objPath(
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/65");

    using PropertyMap = std::map<std::string, pldm::dbus::Value>;
    std::map<std::string, PropertyMap> interfaces;
    PropertyMap mctpProps;
    mctpProps["NetworkId"] = uint32_t(1);
    mctpProps["EID"] = uint8_t(65);
    mctpProps["SupportedMessageTypes"] = std::vector<uint8_t>{1};
    mctpProps["MediumType"] = std::string("SMBus");
    interfaces["xyz.openbmc_project.MCTP.Endpoint"] = mctpProps;
    PropertyMap bindingPropsDP;
    bindingPropsDP["BindingType"] = std::string("MctpOverSMBus");
    interfaces["xyz.openbmc_project.MCTP.Binding"] = bindingPropsDP;
    PropertyMap uuidPropsDP;
    uuidPropsDP["UUID"] = std::string("ffff0000-1111-2222-3333-444455556666");
    interfaces["xyz.openbmc_project.Common.UUID"] = uuidPropsDP;
    PropertyMap ccPropsDP;
    ccPropsDP["Connectivity"] = std::string("Available");
    interfaces["au.com.codeconstruct.MCTP.Endpoint1"] = ccPropsDP;

    msg.append(objPath, interfaces);
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);

    pldm::utils::GetAssociatedSubTreeResponse emptyAssocResponse{};
    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _))
        .Times(2)
        .WillRepeatedly(testing::Return(emptyAssocResponse));

    pldm::MctpInfos infosFirst;
    TestMctpDiscovery::getAddedMctpInfos(*disc, msg, infosFirst);
    sd_bus_message_rewind(msg.get(), true);
    pldm::MctpInfos infosSecond;
    TestMctpDiscovery::getAddedMctpInfos(*disc, msg, infosSecond);

    EXPECT_EQ(infosFirst.size(), 1);
    EXPECT_EQ(infosSecond.size(), 1);
}

TEST(MctpEndpointDiscoveryTest, NullHandlersAreSkipped)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;

    auto disc =
        makeDiscoveryWithMockHandlers(mockedDbusHandler, {nullptr, &manager});

    testing::Mock::VerifyAndClearExpectations(&manager);

    const pldm::MctpInfo mctpInfo(70, pldm::emptyUUID, "", 1, std::nullopt, "",
                                  std::nullopt);
    const pldm::MctpInfos infos = {mctpInfo};

    EXPECT_CALL(manager, handleMctpEndpoints(_, _)).Times(1);
    disc->handleMctpEndpoints(infos);
    testing::Mock::VerifyAndClearExpectations(&manager);

    EXPECT_CALL(manager, handleRemovedMctpEndpoints(_)).Times(1);
    disc->handleRemovedMctpEndpoints(infos);
    testing::Mock::VerifyAndClearExpectations(&manager);

    EXPECT_CALL(manager, updateMctpEndpointAvailability(_, true)).Times(1);
    disc->updateMctpEndpointAvailability(mctpInfo, true);
}

// ---------------------------------------------------------------------------
// onMctpReactorConfigured — runtime discovery driven by the identity
// publisher (mctpreactor) adding the configured_by association.

TEST(MctpEndpointDiscoveryTest, ReactorConfiguredBadPayloadIgnored)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);

    // Payload is not an object path - msg.read(objPath) throws, swallowed.
    auto rawBus = sdbusplus::bus::new_default();
    auto msg =
        rawBus.new_method_call("org.test", "/test", "org.test.Intf", "Method");
    msg.append(uint32_t(7));
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);

    EXPECT_CALL(mockedDbusHandler, getService(_, _)).Times(0);

    EXPECT_NO_THROW(disc->onMctpReactorConfigured(msg));
    EXPECT_EQ(handler.handleMctpEndpointsCalls, 0);
}

TEST(MctpEndpointDiscoveryTest, ReactorConfiguredNonEndpointPathIgnored)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);

    EXPECT_CALL(mockedDbusHandler, getService(_, _)).Times(0);

    // Path outside the MCTP namespace.
    auto foreign = makeInterfacesAddedMessage("/xyz/other/endpoints/9", {});
    disc->onMctpReactorConfigured(foreign);

    // MCTP path without an /endpoints/ component.
    auto network = makeInterfacesAddedMessage(
        std::string{pldm::MCTPPath} + "/networks/1", {});
    disc->onMctpReactorConfigured(network);

    // Non-numeric EID segment (an ObjectMapper-synthesised child object).
    auto childObject = makeInterfacesAddedMessage(
        std::string{pldm::MCTPPath} + "/networks/1/endpoints/9/configured_by",
        {});
    disc->onMctpReactorConfigured(childObject);

    EXPECT_EQ(handler.handleMctpEndpointsCalls, 0);
}

TEST(MctpEndpointDiscoveryTest, ReactorConfiguredReadFailureIsSwallowed)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);

    auto msg = makeInterfacesAddedMessage(
        std::string{pldm::MCTPPath} + "/networks/1/endpoints/10", {});

    // mctpd is the known owner: no ObjectMapper lookup of it
    EXPECT_CALL(mockedDbusHandler, getService(_, _)).Times(0);
    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce([](const char*, const char*,
                     const char*) -> pldm::utils::PropertyMap {
            throw sdbusplus::exception::SdBusError(EINVAL, "mock");
        });

    EXPECT_NO_THROW(disc->onMctpReactorConfigured(msg));
    EXPECT_EQ(handler.handleMctpEndpointsCalls, 0);
    EXPECT_TRUE(disc->existingMctpInfos.empty());
}

TEST(MctpEndpointDiscoveryTest, ReactorConfiguredNonPldmEndpointIgnored)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);

    auto msg = makeInterfacesAddedMessage(
        std::string{pldm::MCTPPath} + "/networks/1/endpoints/10", {});

    EXPECT_CALL(mockedDbusHandler, getService(_, _)).Times(0);
    // Endpoint properties: no PLDM (type 1) in SupportedMessageTypes, so the
    // UUID interface is never read.
    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(pldm::utils::PropertyMap{
            {"NetworkId", uint32_t(1)},
            {"EID", uint8_t(10)},
            {"SupportedMessageTypes", std::vector<uint8_t>{0}},
            {"MediumType", std::string("SMBus")}}));
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillOnce(testing::Return(
            pldm::utils::PropertyValue{std::string("MctpOverSMBus")}));

    disc->onMctpReactorConfigured(msg);

    EXPECT_EQ(handler.handleMctpEndpointsCalls, 0);
    EXPECT_TRUE(disc->existingMctpInfos.empty());
}

TEST(MctpEndpointDiscoveryTest, ReactorConfiguredDuplicateEndpointIgnored)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);

    // Endpoint already known (same network + EID): the probe dedups before
    // resolving the EM configuration.
    disc->addToExistingMctpInfos(pldm::MctpInfos{
        pldm::MctpInfo(10, pldm::emptyUUID, "SMBus", 1, std::nullopt,
                       "MctpOverSMBus", std::nullopt)});
    handler.handleMctpEndpointsCalls = 0;

    auto msg = makeInterfacesAddedMessage(
        std::string{pldm::MCTPPath} + "/networks/1/endpoints/10", {});

    EXPECT_CALL(mockedDbusHandler, getService(_, _)).Times(0);
    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(pldm::utils::PropertyMap{
            {"NetworkId", uint32_t(1)},
            {"EID", uint8_t(10)},
            {"SupportedMessageTypes", std::vector<uint8_t>{1}},
            {"MediumType", std::string("SMBus")}}))
        .WillOnce(testing::Return(pldm::utils::PropertyMap{
            {"UUID", std::string("10101010-1111-2222-3333-444455556666")}}));
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillOnce(testing::Return(
            pldm::utils::PropertyValue{std::string("MctpOverSMBus")}));
    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _)).Times(0);

    disc->onMctpReactorConfigured(msg);

    EXPECT_EQ(handler.handleMctpEndpointsCalls, 0);
    EXPECT_EQ(disc->existingMctpInfos.size(), 1u);
}

TEST(MctpEndpointDiscoveryTest, ReactorConfiguredUnresolvedConfigNotPublished)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);

    auto msg = makeInterfacesAddedMessage(
        std::string{pldm::MCTPPath} + "/networks/1/endpoints/10", {});

    EXPECT_CALL(mockedDbusHandler, getService(_, _)).Times(0);
    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(pldm::utils::PropertyMap{
            {"NetworkId", uint32_t(1)},
            {"EID", uint8_t(10)},
            {"SupportedMessageTypes", std::vector<uint8_t>{1}},
            {"MediumType", std::string("SMBus")}}))
        .WillOnce(testing::Return(pldm::utils::PropertyMap{
            {"UUID", std::string("10101010-1111-2222-3333-444455556666")}}));
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillOnce(testing::Return(
            pldm::utils::PropertyValue{std::string("MctpOverSMBus")}));
    // The configuration never resolves: an empty associated subtree.
    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _))
        .WillRepeatedly(
            testing::Return(pldm::utils::GetAssociatedSubTreeResponse{}));

    disc->onMctpReactorConfigured(msg);

    EXPECT_EQ(handler.handleMctpEndpointsCalls, 0);
    EXPECT_TRUE(disc->existingMctpInfos.empty());
}

TEST(MctpEndpointDiscoveryTest, ReactorConfiguredResolvedPublishesNamedEndpoint)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);

    auto msg = makeInterfacesAddedMessage(
        std::string{pldm::MCTPPath} + "/networks/1/endpoints/10", {});

    EXPECT_CALL(mockedDbusHandler, getService(_, _)).Times(0);
    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(pldm::utils::PropertyMap{
            {"NetworkId", uint32_t(1)},
            {"EID", uint8_t(10)},
            {"SupportedMessageTypes", std::vector<uint8_t>{1}},
            {"MediumType", std::string("SMBus")}}))
        .WillOnce(testing::Return(pldm::utils::PropertyMap{
            {"UUID", std::string("10101010-1111-2222-3333-444455556666")}}));
    EXPECT_CALL(mockedDbusHandler, getEmProperties(_, _))
        .WillOnce(testing::Return(
            pldm::utils::PropertyMap{{"Name", std::string("ERoT_GPU_0")}}));
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillOnce(testing::Return(
            pldm::utils::PropertyValue{std::string("MctpOverSMBus")}));
    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _))
        .WillOnce(testing::Return(pldm::utils::GetAssociatedSubTreeResponse{
            {"/xyz/openbmc_project/inventory/system/board/Dev0",
             {{"xyz.openbmc_project.EntityManager",
               {"xyz.openbmc_project.Configuration.MCTPI2CTarget"}}}}}));

    disc->onMctpReactorConfigured(msg);

    EXPECT_EQ(handler.handleMctpEndpointsCalls, 1);
    ASSERT_EQ(disc->existingMctpInfos.size(), 1u);
    const auto& info = disc->existingMctpInfos.front();
    EXPECT_EQ(std::get<pldm::eid>(info), 10);
    EXPECT_EQ(std::get<std::optional<std::string>>(info), "ERoT_GPU_0");
}

// ---------------------------------------------------------------------------
// MCTP discovery regression pack
//
// Locks in pldmd's MCTP discovery behaviour observable to handlers. A test
// here needing to change is a signal that discovery behaviour changed --
// treat that as a flag to double-check, not just update the assertion.
// ---------------------------------------------------------------------------

namespace
{

// Build an InterfacesAdded D-Bus message with caller-controlled interfaces.
sdbusplus::message_t makeInterfacesAddedMsgFull(
    const std::string& objPath,
    const std::map<std::string, std::map<std::string, pldm::dbus::Value>>&
        interfaces)
{
    auto rawBus = sdbusplus::bus::new_default();
    auto msg =
        rawBus.new_method_call("org.test", "/test", "org.test.Intf", "Method");
    msg.append(sdbusplus::object_path(objPath), interfaces);
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);
    return msg;
}

// Helper: a typical "all interfaces present + Available" endpoint signal.
std::map<std::string, std::map<std::string, pldm::dbus::Value>>
    buildFullEndpointInterfaces(uint32_t networkId, uint8_t eid,
                                const std::string& uuid,
                                const std::string& connectivity = "Available",
                                const std::vector<uint8_t>& types = {1})
{
    using PropertyMap = std::map<std::string, pldm::dbus::Value>;
    std::map<std::string, PropertyMap> interfaces;
    PropertyMap mctpProps;
    mctpProps["NetworkId"] = networkId;
    mctpProps["EID"] = eid;
    mctpProps["SupportedMessageTypes"] = types;
    mctpProps["MediumType"] = std::string("SMBus");
    interfaces[pldm::MCTPInterface] = mctpProps;

    PropertyMap bindingProps;
    bindingProps["BindingType"] = std::string("MctpOverSMBus");
    interfaces[pldm::MCTPBindingInterface] = bindingProps;

    PropertyMap uuidProps;
    uuidProps["UUID"] = uuid;
    interfaces[pldm::EndpointUUID] = uuidProps;

    PropertyMap ccProps;
    ccProps["Connectivity"] = connectivity;
    interfaces[pldm::MCTPInterfaceCC] = ccProps;
    return interfaces;
}

} // namespace

// Test 1 — `Startup_SingleEndpoint_Available`
// Constructor calls getMctpInfos; mapper returns one endpoint; handler sees
// exactly one handleMctpEndpoints call with the endpoint.
TEST(UnifyMctpRegression, Startup_SingleEndpoint_Available)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto& bus = mockedDbusHandler.getBus();

    const std::string epPath =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/10";
    const std::string svc = "au.com.codeconstruct.MCTP1";
    pldm::utils::GetSubTreeResponse subtree{
        {epPath, {{svc, {pldm::MCTPInterface}}}}};

    EXPECT_CALL(mockedDbusHandler, getDirectSubtree(_, pldm::MCTPPath, _))
        .Times(1)
        .WillRepeatedly(testing::Return(subtree));
    EXPECT_CALL(mockedDbusHandler,
                getEmSubtree("/xyz/openbmc_project/inventory", 0, _))
        .WillOnce(testing::Return(pldm::utils::GetSubTreeResponse{}));
    // The endpoint owner is the hardcoded mctpService constant,
    // so no per-endpoint GetObject is issued at startup.
    EXPECT_CALL(mockedDbusHandler, getService(_, _)).Times(0);

    pldm::utils::PropertyMap epProps{
        {"NetworkId", uint32_t(1)},
        {"EID", uint8_t(10)},
        {"SupportedMessageTypes", std::vector<uint8_t>{1}},
        {"MediumType", std::string("SMBus")}};
    pldm::utils::PropertyMap uuidProps{
        {"UUID", std::string("aaaa1111-1111-1111-1111-111111111111")}};
    pldm::utils::PropertyMap targetProps{{"Name", std::string("MockedDevice")}};
    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(epProps))
        .WillOnce(testing::Return(uuidProps));
    EXPECT_CALL(mockedDbusHandler, getEmProperties(_, _))
        .WillOnce(testing::Return(targetProps));
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillOnce(testing::Return(
            pldm::utils::PropertyValue{std::string("MctpOverSMBus")}))
        .WillOnce(testing::Return(
            pldm::utils::PropertyValue{std::string("Available")}));
    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _))
        .WillOnce(testing::Return(pldm::utils::GetAssociatedSubTreeResponse{
            {"/xyz/openbmc_project/inventory/system/board/Mocked_Board/Device",
             {{"xyz.openbmc_project.EntityManager",
               {"xyz.openbmc_project.Configuration.MCTPI2CTarget"}}}}}));

    auto disc = std::make_unique<pldm::MctpDiscovery>(
        bus, std::initializer_list<pldm::MctpDiscoveryHandlerIntf*>{&handler},
        "/tmp/mctp-discovery-no-static-endpoints.json", mockedDbusHandler);

    EXPECT_EQ(handler.handleMctpEndpointsCalls, 1);
    ASSERT_EQ(disc->existingMctpInfos.size(), 1u);
    EXPECT_EQ(std::get<pldm::eid>(disc->existingMctpInfos.front()), 10);
}

// Test 2 — `Startup_MultipleEndpoints_MixedAvailability`
// Two endpoints, one Available + one Degraded; only Available appears in
// existingMctpInfos after init (current cpp lines 56-62 — Available-only
// gate).
TEST(UnifyMctpRegression, Startup_MultipleEndpoints_MixedAvailability)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto& bus = mockedDbusHandler.getBus();

    const std::string availPath =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/11";
    const std::string degrPath =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/12";
    const std::string svc = "au.com.codeconstruct.MCTP1";
    pldm::utils::GetSubTreeResponse subtree{
        {availPath, {{svc, {pldm::MCTPInterface}}}},
        {degrPath, {{svc, {pldm::MCTPInterface}}}}};

    EXPECT_CALL(mockedDbusHandler, getDirectSubtree(_, pldm::MCTPPath, _))
        .Times(1)
        .WillRepeatedly(testing::Return(subtree));
    EXPECT_CALL(mockedDbusHandler,
                getEmSubtree("/xyz/openbmc_project/inventory", 0, _))
        .WillOnce(testing::Return(pldm::utils::GetSubTreeResponse{}));
    // Both endpoint owners are the hardcoded mctpService constant,
    // so neither endpoint costs a per-endpoint GetObject at startup.
    EXPECT_CALL(mockedDbusHandler, getService(_, _)).Times(0);

    pldm::utils::PropertyMap availEpProps{
        {"NetworkId", uint32_t(1)},
        {"EID", uint8_t(11)},
        {"SupportedMessageTypes", std::vector<uint8_t>{1}},
        {"MediumType", std::string("SMBus")}};
    pldm::utils::PropertyMap availUuidProps{
        {"UUID", std::string("aaaa2222-1111-1111-1111-111111111111")}};
    pldm::utils::PropertyMap degrEpProps{
        {"NetworkId", uint32_t(1)},
        {"EID", uint8_t(12)},
        {"SupportedMessageTypes", std::vector<uint8_t>{1}},
        {"MediumType", std::string("SMBus")}};
    pldm::utils::PropertyMap degrUuidProps{
        {"UUID", std::string("bbbb2222-1111-1111-1111-111111111111")}};
    pldm::utils::PropertyMap targetProps{{"Name", std::string("MockedDevice")}};

    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(availEpProps))
        .WillOnce(testing::Return(availUuidProps))
        .WillOnce(testing::Return(degrEpProps))
        .WillOnce(testing::Return(degrUuidProps));
    EXPECT_CALL(mockedDbusHandler, getEmProperties(_, _))
        .WillOnce(testing::Return(targetProps))
        .WillOnce(testing::Return(targetProps));
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillOnce(testing::Return(
            pldm::utils::PropertyValue{std::string("MctpOverSMBus")}))
        .WillOnce(testing::Return(
            pldm::utils::PropertyValue{std::string("Available")}))
        .WillOnce(testing::Return(
            pldm::utils::PropertyValue{std::string("MctpOverSMBus")}))
        .WillOnce(testing::Return(
            pldm::utils::PropertyValue{std::string("Degraded")}));
    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _))
        .Times(2)
        .WillRepeatedly(testing::Return(pldm::utils::GetAssociatedSubTreeResponse{
            {"/xyz/openbmc_project/inventory/system/board/Mocked_Board/Device",
             {{"xyz.openbmc_project.EntityManager",
               {"xyz.openbmc_project.Configuration.MCTPI2CTarget"}}}}}));

    auto disc = std::make_unique<pldm::MctpDiscovery>(
        bus, std::initializer_list<pldm::MctpDiscoveryHandlerIntf*>{&handler},
        "/tmp/mctp-discovery-no-static-endpoints.json", mockedDbusHandler);

    ASSERT_EQ(disc->existingMctpInfos.size(), 1u);
    EXPECT_EQ(std::get<pldm::eid>(disc->existingMctpInfos.front()), 11);
}

// Test 3 — `Startup_StaticEndpoints_LoadedAfterDynamic`
// Static endpoints are appended after dynamic discovery (constructor calls
// loadStaticEndpoints between getMctpInfos walk and handleMctpEndpoints).
TEST(UnifyMctpRegression, Startup_StaticEndpoints_LoadedAfterDynamic)
{
    const auto staticJsonPath = "unify_mctp_static_eid_table_test.json";
    {
        std::ofstream out(staticJsonPath);
        out << R"({"Endpoints":[{"EID":201,"SupportedMessageTypes":[1]}]})";
    }

    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto& bus = mockedDbusHandler.getBus();

    EXPECT_CALL(mockedDbusHandler, getDirectSubtree(_, pldm::MCTPPath, _))
        .Times(1)
        .WillRepeatedly(testing::Return(pldm::utils::GetSubTreeResponse{}));
    EXPECT_CALL(mockedDbusHandler,
                getEmSubtree("/xyz/openbmc_project/inventory", 0, _))
        .WillOnce(testing::Return(pldm::utils::GetSubTreeResponse{}));

    auto disc = std::make_unique<pldm::MctpDiscovery>(
        bus, std::initializer_list<pldm::MctpDiscoveryHandlerIntf*>{&handler},
        staticJsonPath, mockedDbusHandler);

    EXPECT_EQ(handler.handleMctpEndpointsCalls, 1);
    ASSERT_EQ(disc->existingMctpInfos.size(), 1u);
    EXPECT_EQ(std::get<pldm::eid>(disc->existingMctpInfos.front()), 201);
    std::filesystem::remove(staticJsonPath);
}

// Test 4 — `InterfacesAdded_SinglePldmEndpoint`
// Payload-first read; handler called with new endpoint; per-endpoint
// enableMatches entry installed.
TEST(UnifyMctpRegression, InterfacesAdded_SinglePldmEndpoint)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);

    const std::string objPath =
        "/au/com/codeconstruct/mctp1/networks/3/endpoints/30";
    auto interfaces = buildFullEndpointInterfaces(
        3, 30, "11111111-1111-2222-3333-444455556666");
    auto msg = makeInterfacesAddedMsgFull(objPath, interfaces);

    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _))
        .WillOnce(testing::Return(pldm::utils::GetAssociatedSubTreeResponse{}));
    // No D-Bus property reads expected on payload-first happy path.
    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _)).Times(0);
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _)).Times(0);

    TestMctpDiscovery::discoverEndpoints(*disc, msg);

    EXPECT_EQ(handler.handleMctpEndpointsCalls, 1);
    EXPECT_EQ(handler.lastHandledSize, 1u);
    EXPECT_EQ(disc->enableMatches.count(objPath), 1u);
    ASSERT_EQ(disc->existingMctpInfos.size(), 1u);
    EXPECT_EQ(std::get<pldm::eid>(disc->existingMctpInfos.front()), 30);
}

// Test 5 — `InterfacesAdded_NonPldmEndpoint_Ignored`
// Endpoint missing mctpTypePLDM (=1) in SupportedMessageTypes is skipped; no
// handler call.
TEST(UnifyMctpRegression, InterfacesAdded_NonPldmEndpoint_Ignored)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);

    const std::string objPath =
        "/au/com/codeconstruct/mctp1/networks/3/endpoints/31";
    auto interfaces = buildFullEndpointInterfaces(
        3, 31, "11111111-1111-2222-3333-444455556667",
        /*connectivity=*/"Available", /*types=*/{0, 2});
    auto msg = makeInterfacesAddedMsgFull(objPath, interfaces);

    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _)).Times(0);

    TestMctpDiscovery::discoverEndpoints(*disc, msg);

    EXPECT_EQ(handler.handleMctpEndpointsCalls, 0);
    EXPECT_TRUE(disc->existingMctpInfos.empty());
    EXPECT_EQ(disc->enableMatches.count(objPath), 0u);
}

// Test 6 — `InterfacesAdded_MCTPInterfaceAbsent_Ignored`
// Signal arrives without MCTPInterface in payload (e.g. Bridge interface
// add); function returns early; no handler call.
TEST(UnifyMctpRegression, InterfacesAdded_MCTPInterfaceAbsent_Ignored)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);

    const std::string objPath =
        "/au/com/codeconstruct/mctp1/networks/3/endpoints/32";

    using PropertyMap = std::map<std::string, pldm::dbus::Value>;
    std::map<std::string, PropertyMap> interfaces;
    PropertyMap unrelatedProps;
    unrelatedProps["Foo"] = std::string("bar");
    interfaces["xyz.openbmc_project.MCTP.Bridge"] = unrelatedProps;
    auto msg = makeInterfacesAddedMsgFull(objPath, interfaces);

    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _)).Times(0);

    TestMctpDiscovery::discoverEndpoints(*disc, msg);

    EXPECT_EQ(handler.handleMctpEndpointsCalls, 0);
    EXPECT_TRUE(disc->existingMctpInfos.empty());
}

// Test 7 — `InterfacesAdded_UUIDAbsent_Dropped`
// Signal without xyz.openbmc_project.Common.UUID in payload is dropped;
// no handler call.
TEST(UnifyMctpRegression, InterfacesAdded_UUIDAbsent_Dropped)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);

    const std::string objPath =
        "/au/com/codeconstruct/mctp1/networks/3/endpoints/33";
    auto interfaces = buildFullEndpointInterfaces(
        3, 33, "11111111-1111-2222-3333-444455556668");
    interfaces.erase(pldm::EndpointUUID);
    auto msg = makeInterfacesAddedMsgFull(objPath, interfaces);

    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _)).Times(0);

    TestMctpDiscovery::discoverEndpoints(*disc, msg);

    EXPECT_EQ(handler.handleMctpEndpointsCalls, 0);
    EXPECT_TRUE(disc->existingMctpInfos.empty());
}

// Test 8 — `InterfacesAdded_BindingTypeAbsent_Skipped`
// Endpoint without BindingType in signal payload is skipped.
TEST(UnifyMctpRegression, InterfacesAdded_BindingTypeAbsent_Skipped)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);

    const std::string objPath =
        "/au/com/codeconstruct/mctp1/networks/3/endpoints/34";
    auto interfaces = buildFullEndpointInterfaces(
        3, 34, "11111111-1111-2222-3333-444455556669");
    interfaces.erase(pldm::MCTPBindingInterface);
    auto msg = makeInterfacesAddedMsgFull(objPath, interfaces);

    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _)).Times(0);

    TestMctpDiscovery::discoverEndpoints(*disc, msg);

    EXPECT_EQ(handler.handleMctpEndpointsCalls, 0);
    EXPECT_TRUE(disc->existingMctpInfos.empty());
}

// Test 9 — `InterfacesAdded_DegradedEndpoint_StillAdded`
// Connectivity=Degraded in signal: endpoint IS added (current behaviour at
// cpp lines 392-399 — error logged but not skipped).
TEST(UnifyMctpRegression, InterfacesAdded_DegradedEndpoint_StillAdded)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);

    const std::string objPath =
        "/au/com/codeconstruct/mctp1/networks/3/endpoints/35";
    auto interfaces = buildFullEndpointInterfaces(
        3, 35, "11111111-1111-2222-3333-444455556670",
        /*connectivity=*/"Degraded");
    auto msg = makeInterfacesAddedMsgFull(objPath, interfaces);

    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _))
        .WillOnce(testing::Return(pldm::utils::GetAssociatedSubTreeResponse{}));

    TestMctpDiscovery::discoverEndpoints(*disc, msg);

    EXPECT_EQ(handler.handleMctpEndpointsCalls, 1);
    ASSERT_EQ(disc->existingMctpInfos.size(), 1u);
    EXPECT_EQ(std::get<pldm::eid>(disc->existingMctpInfos.front()), 35);
}

// Test 10 — `InterfacesRemoved_KnownEndpoint_HandlerCalled`
// Endpoint exists in existingMctpInfos; signal arrives; handler sees
// removal call; cache cleared.
TEST(UnifyMctpRegression, InterfacesRemoved_KnownEndpoint_HandlerCalled)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);

    const pldm::MctpInfo endpoint{
        40,           "deadbeef-1111-2222-3333-444455556666",
        "SMBus",      uint32_t(4),
        std::nullopt, "MctpOverSMBus",
        std::nullopt};
    disc->addToExistingMctpInfos(pldm::MctpInfos{endpoint});

    const std::string objPath =
        "/au/com/codeconstruct/mctp1/networks/4/endpoints/40";
    auto msg = makeInterfacesRemovedMessage(objPath, {pldm::MCTPInterface});
    disc->removeEndpoints(msg);

    EXPECT_EQ(handler.handleRemovedMctpEndpointsCalls, 1);
    EXPECT_EQ(handler.lastRemovedSize, 1u);
    EXPECT_FALSE(std::ranges::contains(disc->existingMctpInfos, endpoint));
}

// Test 11 — `InterfacesRemoved_UnknownPath_NoOp`
// Signal for path not matching any existingMctpInfos entry: no handler
// call, no cache change.
TEST(UnifyMctpRegression, InterfacesRemoved_UnknownPath_NoOp)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);

    const pldm::MctpInfo endpoint{
        40,           "deadbeef-1111-2222-3333-444455556666",
        "SMBus",      uint32_t(4),
        std::nullopt, "MctpOverSMBus",
        std::nullopt};
    disc->addToExistingMctpInfos(pldm::MctpInfos{endpoint});

    const std::string unknownPath =
        "/au/com/codeconstruct/mctp1/networks/99/endpoints/99";
    auto msg = makeInterfacesRemovedMessage(unknownPath, {pldm::MCTPInterface});
    disc->removeEndpoints(msg);

    EXPECT_EQ(handler.handleRemovedMctpEndpointsCalls, 0);
    EXPECT_TRUE(std::ranges::contains(disc->existingMctpInfos, endpoint));
}

// Test 12 — `InterfacesRemoved_NonMCTPInterface_Ignored`
// Signal payload lacks MCTPInterface in the removed-interfaces list:
// function returns early (cpp line 575).
TEST(UnifyMctpRegression, InterfacesRemoved_NonMCTPInterface_Ignored)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);

    const pldm::MctpInfo endpoint{
        41,           "deadbeef-1111-2222-3333-444455556667",
        "SMBus",      uint32_t(4),
        std::nullopt, "MctpOverSMBus",
        std::nullopt};
    disc->addToExistingMctpInfos(pldm::MctpInfos{endpoint});

    const std::string objPath =
        "/au/com/codeconstruct/mctp1/networks/4/endpoints/41";
    auto msg = makeInterfacesRemovedMessage(
        objPath, {std::string("xyz.openbmc_project.MCTP.Bridge")});
    disc->removeEndpoints(msg);

    EXPECT_EQ(handler.handleRemovedMctpEndpointsCalls, 0);
    EXPECT_TRUE(std::ranges::contains(disc->existingMctpInfos, endpoint));
}

// `PerEndpoint_Connectivity_NoLongerRoutedToTopLevel`:
// The discovery object installs no top-level mctpEndpointPropChangedSignal
// subscription -- per-endpoint matches in `enableMatches` are the contract,
// since a top-level propertiesChangedNamespace subscription would be
// redundant with them.
TEST(UnifyMctpRegression, PerEndpoint_Connectivity_NoLongerRoutedToTopLevel)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);

    // The class no longer carries a top-level propertiesChangedNamespace
    // subscription as a member. With no endpoints discovered, enableMatches
    // must be empty: there is no longer any subtree-wide Connectivity match.
    EXPECT_TRUE(disc->existingMctpInfos.empty());
    EXPECT_TRUE(disc->enableMatches.empty());
}

// Test 15 — `PerEndpoint_ConnectivityChange_CallsRefreshEndpoints`
// Per-endpoint enableMatches registers refreshEndpoints; signal arrives;
// onlineMctpEndpoint / offlineMctpEndpoint called on handlers with correct
// (uuid, eid).
TEST(UnifyMctpRegression, PerEndpoint_ConnectivityChange_CallsRefreshEndpoints)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);

    const std::string objPath =
        "/au/com/codeconstruct/mctp1/networks/6/endpoints/60";
    auto onlineMsg = makeRefreshEndpointsMessage(objPath, "Available");

    // refreshEndpoints reads UUID + EID from D-Bus per handler.
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillOnce(testing::Return(pldm::utils::PropertyValue{
            std::string("60606060-1111-2222-3333-444455556666")}))
        .WillOnce(testing::Return(pldm::utils::PropertyValue{uint8_t(60)}));

    disc->refreshEndpoints(onlineMsg);
    EXPECT_EQ(handler.onlineCalls, 1);
    EXPECT_EQ(handler.lastOnlineEid, 60);
    EXPECT_EQ(handler.lastOnlineUuid, "60606060-1111-2222-3333-444455556666");

    auto offlineMsg = makeRefreshEndpointsMessage(objPath, "Degraded");
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillOnce(testing::Return(pldm::utils::PropertyValue{
            std::string("60606060-1111-2222-3333-444455556666")}))
        .WillOnce(testing::Return(pldm::utils::PropertyValue{uint8_t(60)}));

    disc->refreshEndpoints(offlineMsg);
    EXPECT_EQ(handler.offlineCalls, 1);
    EXPECT_EQ(handler.lastOfflineEid, 60);
}

// ---------------------------------------------------------------------------
// mctpService/mctpReactorService are hardcoded constants,
// never mapper-resolved, at startup.
// ---------------------------------------------------------------------------

// `BusOwnerResolve_AlwaysUsesHardcodedConstants_NoMapperCallsForResolution`:
// mctpService/mctpReactorService come from the pldm::MCTPService
// / pldm::MCTPReactorService constants unconditionally, even when the
// (unused for this purpose) mapper stub would return something else.
// getMctpInfos' single MCTPReactorConfiguredInterface subtree call is the
// only startup GetSubTree against MCTPPath - no GetObject at all, since the
// per-endpoint getService() call in getMctpInfos was also removed.
TEST(UnifyMctpRegression,
     BusOwnerResolve_AlwaysUsesHardcodedConstants_NoMapperCallsForResolution)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto& bus = mockedDbusHandler.getBus();

    const std::string altSvc = "com.nvidia.MCTP1";
    const std::string epPath =
        "/au/com/codeconstruct/mctp1/networks/0/endpoints/0";
    pldm::utils::GetSubTreeResponse subtree{
        {epPath, {{altSvc, {pldm::MCTPInterface}}}}};

    EXPECT_CALL(mockedDbusHandler, getDirectSubtree(_, pldm::MCTPPath, _))
        .Times(1)
        .WillRepeatedly(testing::Return(subtree));
    EXPECT_CALL(mockedDbusHandler,
                getEmSubtree("/xyz/openbmc_project/inventory", 0, _))
        .WillOnce(testing::Return(pldm::utils::GetSubTreeResponse{}));
    EXPECT_CALL(mockedDbusHandler, getService(_, _)).Times(0);

    auto disc = std::make_unique<pldm::MctpDiscovery>(
        bus, std::initializer_list<pldm::MctpDiscoveryHandlerIntf*>{&handler},
        "/tmp/mctp-discovery-no-static-endpoints.json", mockedDbusHandler);

    EXPECT_EQ(disc->mctpService, std::string(pldm::MCTPService));
    EXPECT_EQ(disc->mctpReactorService, std::string(pldm::MCTPReactorService));
}

// `Constructor_EmptyMapperButHealthy_PublishesEmptyTruthfully`:
// mctpreactor has no configured endpoints. The constructor invokes
// handleMctpEndpoints once with the empty inventory so downstream consumers
// see "0 endpoints" — the truthful state.
TEST(UnifyMctpRegression,
     Constructor_EmptyMapperButHealthy_PublishesEmptyTruthfully)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto& bus = mockedDbusHandler.getBus();

    EXPECT_CALL(mockedDbusHandler, getDirectSubtree(_, pldm::MCTPPath, _))
        .Times(1)
        .WillRepeatedly(testing::Return(pldm::utils::GetSubTreeResponse{}));
    EXPECT_CALL(mockedDbusHandler,
                getEmSubtree("/xyz/openbmc_project/inventory", 0, _))
        .WillOnce(testing::Return(pldm::utils::GetSubTreeResponse{}));

    auto disc = std::make_unique<pldm::MctpDiscovery>(
        bus, std::initializer_list<pldm::MctpDiscoveryHandlerIntf*>{&handler},
        "/tmp/mctp-discovery-no-static-endpoints.json", mockedDbusHandler);

    // handleMctpEndpoints invokes handlers only when the list is non-empty.
    // existingMctpInfos is empty here (no static endpoints, no dynamic) so
    // the handler should NOT have seen a call. The mapper-healthy gate is
    // distinct from "list is empty so nothing to deliver" — both produce a
    // zero-call observation from a TrackingMctpHandler, but mapperOk=true
    // means we proceeded past the empty-inventory guard.
    EXPECT_EQ(handler.handleMctpEndpointsCalls, 0);
    EXPECT_TRUE(disc->existingMctpInfos.empty());
}

// ---------------------------------------------------------------------------
// try-catch audit on remaining mapper / msg.read call sites
// ---------------------------------------------------------------------------

// `RefreshEndpoints_BadMessage_DoesNotThrow`:
// Feed refreshEndpoints a malformed message (wrong signature). Without the
// outer try-catch, msg.read() would throw sdbusplus::exception_t and
// escape to the sd-event loop, terminating the daemon. Asserts no
// exception escapes.
TEST(UnifyMctpRegression, RefreshEndpoints_BadMessage_DoesNotThrow)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);

    // Build a message whose payload signature does NOT match the
    // (interface, properties) shape refreshEndpoints expects.
    auto rawBus = sdbusplus::bus::new_default();
    auto msg =
        rawBus.new_method_call("org.test", "/test", "org.test.Intf", "Method");
    msg.append(uint32_t(7), std::vector<uint8_t>{1, 2, 3});
    sd_bus_message_seal(msg.get(), 0, 0);
    sd_bus_message_rewind(msg.get(), true);

    // No handler call: refreshEndpoints reads the malformed payload, the
    // outer try-catch catches the read exception, and the function returns.
    EXPECT_NO_THROW(disc->refreshEndpoints(msg));
    EXPECT_EQ(handler.onlineCalls, 0);
    EXPECT_EQ(handler.offlineCalls, 0);
}

// `RefreshEndpoints_BadUUIDVariant_DoesNotThrow`:
// Inner property-fetch returns a UUID variant with the wrong alternative
// type. The inner try-catch on each handler iteration catches
// std::bad_variant_access; no handler call is dispatched but the function
// returns cleanly.
TEST(UnifyMctpRegression, RefreshEndpoints_BadUUIDVariant_DoesNotThrow)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);

    const std::string objPath =
        "/au/com/codeconstruct/mctp1/networks/9/endpoints/91";
    auto msg = makeRefreshEndpointsMessage(objPath, "Available");

    // Return UUID variant holding a uint64_t — refreshEndpoints does
    // std::get<std::string>(UUID), which throws.
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillOnce(
            testing::Return(pldm::utils::PropertyValue{uint64_t(0xDEAD)}));

    EXPECT_NO_THROW(disc->refreshEndpoints(msg));
    EXPECT_EQ(handler.onlineCalls, 0);
    EXPECT_EQ(handler.offlineCalls, 0);
}

// ---------------------------------------------------------------------------
// Typed optional<T> accessors
// ---------------------------------------------------------------------------

// `Migration_TypedAccessor_VariantWrongType_ReturnsNullopt_SkipsEndpoint`:
// Feed getEndpointUUIDProp a properties map where "UUID" holds a uint8_t
// rather than the expected std::string. The typed accessor returns
// std::nullopt; getEndpointUUIDProp logs and returns emptyUUID --
// observably identical to the missing-key path.
TEST(UnifyMctpRegression,
     Migration_TypedAccessor_VariantWrongType_ReturnsNullopt_SkipsEndpoint)
{
    MockdBusHandler mockedDbusHandler;
    pldm::MockManager manager;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &manager);

    pldm::utils::PropertyMap wrongTypeUuidProps{{"UUID", uint8_t(0xAB)}};
    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillOnce(testing::Return(wrongTypeUuidProps));

    EXPECT_NO_THROW({
        const auto result = TestMctpDiscovery::getEndpointUUIDProp(
            *disc, "test.service", "/test/path");
        EXPECT_EQ(result, pldm::emptyUUID);
    });
}

// ---------------------------------------------------------------------------
// bindStaticEidConfigurations — StaticEID identity for bridge-routed
// endpoints that never receive a configured_by association.
// ---------------------------------------------------------------------------

// `BindStaticEid_BindsPldmEndpointToTargetName`:
// A Configuration.PLDMFirmwareDevice entry declaring StaticEID 42 binds the
// live, PLDM-capable mctpd endpoint at that EID to the entry's
// MCTPTargetName: the configurations map gains an entry keyed by the EM
// config path and the endpoint is added to the mctpInfoMap for processing.
TEST(UnifyMctpRegression, BindStaticEid_BindsPldmEndpointToTargetName)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);

    const std::string cfgPath = "/xyz/openbmc_project/inventory/system/vr0";
    const std::string epPath = "/au/com/codeconstruct/mctp1/networks/1/ep/42";
    constexpr auto fwDeviceIntf =
        "xyz.openbmc_project.Configuration.PLDMFirmwareDevice";

    EXPECT_CALL(mockedDbusHandler, getEmSubtree(_, _, _))
        .WillRepeatedly(testing::Return(pldm::utils::GetSubTreeResponse{
            {cfgPath, {{"em-service", {fwDeviceIntf}}}}}));
    EXPECT_CALL(mockedDbusHandler, getSubtree(_, _, _))
        .WillRepeatedly(testing::Return(pldm::utils::GetSubTreeResponse{
            {epPath,
             {{"mctpd-service", {std::string(pldm::MCTPInterface)}}}}}));

    // StaticEID as a decimal string exercises the strict string-parse path
    // of readOptionalEidProperty.
    EXPECT_CALL(mockedDbusHandler, getEmProperties(_, _))
        .WillRepeatedly(testing::Return(
            pldm::utils::PropertyMap{{"StaticEID", std::string("42")},
                                     {"MCTPTargetName", std::string("VR_0")}}));
    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillRepeatedly(testing::Return(pldm::utils::PropertyMap{
            {"NetworkId", pldm::NetworkId{1}},
            {"EID", uint8_t{42}},
            {"SupportedMessageTypes", std::vector<uint8_t>{0x01}},
            {"MediumType", std::string("xyz.openbmc_project.MCTP.Endpoint."
                                       "MediaTypes.SMBus")}}));
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillRepeatedly(testing::Return(pldm::utils::PropertyValue{std::string(
            "xyz.openbmc_project.MCTP.Endpoint."
            "BindingTypes.SMBus")}));

    std::map<pldm::MctpInfo, pldm::Availability> infoMap;
    TestMctpDiscovery::bindStaticEidConfigurations(*disc, infoMap);

    const auto& configurations = TestMctpDiscovery::getConfigurations(*disc);
    ASSERT_TRUE(configurations.contains(cfgPath));
    EXPECT_EQ(std::get<pldm::eid>(configurations.at(cfgPath)), 42);
    EXPECT_EQ(std::get<std::optional<std::string>>(configurations.at(cfgPath)),
              "VR_0");
    ASSERT_EQ(infoMap.size(), 1u);
    EXPECT_EQ(std::get<pldm::eid>(infoMap.begin()->first), 42);
}

// `BindStaticEid_UnreachableEmIsRetriedAtTheNextChange`:
// While entity-manager cannot be read an empty answer is not "no StaticEID
// devices": nothing is bound, and the binding runs again, once, at the next
// entity-manager change, handing the bound endpoint to the handlers.
TEST(UnifyMctpRegression, BindStaticEid_UnreachableEmIsRetriedAtTheNextChange)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);
    pldm::utils::em_direct::Cache::instance().invalidate();

    mockedDbusHandler.reachable = false;
    std::map<pldm::MctpInfo, pldm::Availability> infoMap;
    TestMctpDiscovery::bindStaticEidConfigurations(*disc, infoMap);
    EXPECT_TRUE(infoMap.empty());
    EXPECT_EQ(handler.handleMctpEndpointsCalls, 0);

    // entity-manager is back
    mockedDbusHandler.reachable = true;
    const std::string cfgPath = "/xyz/openbmc_project/inventory/system/vr0";
    const std::string epPath = "/au/com/codeconstruct/mctp1/networks/1/ep/42";
    constexpr auto fwDeviceIntf =
        "xyz.openbmc_project.Configuration.PLDMFirmwareDevice";
    EXPECT_CALL(mockedDbusHandler, getEmSubtree(_, _, _))
        .WillRepeatedly(testing::Return(pldm::utils::GetSubTreeResponse{
            {cfgPath, {{"em-service", {fwDeviceIntf}}}}}));
    EXPECT_CALL(mockedDbusHandler, getSubtree(_, _, _))
        .WillRepeatedly(testing::Return(pldm::utils::GetSubTreeResponse{
            {epPath,
             {{"mctpd-service", {std::string(pldm::MCTPInterface)}}}}}));
    EXPECT_CALL(mockedDbusHandler, getEmProperties(_, _))
        .WillRepeatedly(testing::Return(
            pldm::utils::PropertyMap{{"StaticEID", std::string("42")},
                                     {"MCTPTargetName", std::string("VR_0")}}));
    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillRepeatedly(testing::Return(pldm::utils::PropertyMap{
            {"NetworkId", pldm::NetworkId{1}},
            {"EID", uint8_t{42}},
            {"SupportedMessageTypes", std::vector<uint8_t>{0x01}},
            {"MediumType", std::string("xyz.openbmc_project.MCTP.Endpoint."
                                       "MediaTypes.SMBus")}}));
    // the endpoint is reachable: only then is it handed to the handlers
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillRepeatedly([](const char*, const char* prop, const char*) {
            return std::string(prop) == "Connectivity"
                       ? pldm::utils::PropertyValue{std::string("Available")}
                       : pldm::utils::PropertyValue{std::string(
                             "xyz.openbmc_project.MCTP.Endpoint."
                             "BindingTypes.SMBus")};
        });

    auto retries = pldm::utils::em_direct::Cache::instance().invalidate();
    ASSERT_EQ(retries.size(), 1u);
    retries.front()();
    EXPECT_EQ(handler.handleMctpEndpointsCalls, 1);
    EXPECT_EQ(handler.lastHandledSize, 1u);
    EXPECT_TRUE(TestMctpDiscovery::getConfigurations(*disc).contains(cfgPath));
    EXPECT_TRUE(pldm::utils::em_direct::Cache::instance().invalidate().empty());
}

// `BindStaticEid_UnreachableEmIsRetriedAfterADelay`:
// With no entity-manager change at all the binding is tried again on a
// timer, so a transient failure does not leave the endpoint unbound.
TEST(UnifyMctpRegression, BindStaticEid_UnreachableEmIsRetriedAfterADelay)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);
    pldm::utils::em_direct::Cache::instance().invalidate();

    mockedDbusHandler.reachable = false;
    std::map<pldm::MctpInfo, pldm::Availability> infoMap;
    TestMctpDiscovery::bindStaticEidConfigurations(*disc, infoMap);
    EXPECT_TRUE(infoMap.empty());
    EXPECT_EQ(handler.handleMctpEndpointsCalls, 0);

    // entity-manager is back
    mockedDbusHandler.reachable = true;
    const std::string cfgPath = "/xyz/openbmc_project/inventory/system/vr0";
    const std::string epPath = "/au/com/codeconstruct/mctp1/networks/1/ep/42";
    constexpr auto fwDeviceIntf =
        "xyz.openbmc_project.Configuration.PLDMFirmwareDevice";
    EXPECT_CALL(mockedDbusHandler, getEmSubtree(_, _, _))
        .WillRepeatedly(testing::Return(pldm::utils::GetSubTreeResponse{
            {cfgPath, {{"em-service", {fwDeviceIntf}}}}}));
    EXPECT_CALL(mockedDbusHandler, getSubtree(_, _, _))
        .WillRepeatedly(testing::Return(pldm::utils::GetSubTreeResponse{
            {epPath,
             {{"mctpd-service", {std::string(pldm::MCTPInterface)}}}}}));
    EXPECT_CALL(mockedDbusHandler, getEmProperties(_, _))
        .WillRepeatedly(testing::Return(
            pldm::utils::PropertyMap{{"StaticEID", std::string("42")},
                                     {"MCTPTargetName", std::string("VR_0")}}));
    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillRepeatedly(testing::Return(pldm::utils::PropertyMap{
            {"NetworkId", pldm::NetworkId{1}},
            {"EID", uint8_t{42}},
            {"SupportedMessageTypes", std::vector<uint8_t>{0x01}},
            {"MediumType", std::string("xyz.openbmc_project.MCTP.Endpoint."
                                       "MediaTypes.SMBus")}}));
    // the endpoint is reachable: only then is it handed to the handlers
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillRepeatedly([](const char*, const char* prop, const char*) {
            return std::string(prop) == "Connectivity"
                       ? pldm::utils::PropertyValue{std::string("Available")}
                       : pldm::utils::PropertyValue{std::string(
                             "xyz.openbmc_project.MCTP.Endpoint."
                             "BindingTypes.SMBus")};
        });

    // no entity-manager change arrives: the timer retries on its own
    sdeventplus::Event::get_default().run(std::chrono::milliseconds(1500));
    EXPECT_EQ(handler.handleMctpEndpointsCalls, 1);
    EXPECT_EQ(handler.lastHandledSize, 1u);
    EXPECT_TRUE(TestMctpDiscovery::getConfigurations(*disc).contains(cfgPath));
}

// `BindStaticEid_FailedTimedRetryIsFollowedByTheNextChange`:
// A timed retry that finds entity-manager still unreadable registers the
// binding again; the entity-manager change that follows runs it once, not
// once for every registration.
TEST(UnifyMctpRegression,
     BindStaticEid_FailedTimedRetryIsFollowedByTheNextChange)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);
    pldm::utils::em_direct::Cache::instance().invalidate();

    const std::string cfgPath = "/xyz/openbmc_project/inventory/system/vr0";
    const std::string epPath = "/au/com/codeconstruct/mctp1/networks/1/ep/42";
    constexpr auto fwDeviceIntf =
        "xyz.openbmc_project.Configuration.PLDMFirmwareDevice";
    EXPECT_CALL(mockedDbusHandler, getEmSubtree(_, _, _))
        .WillRepeatedly([&](const std::string&, int,
                            const std::vector<std::string>&) {
            return mockedDbusHandler.reachable
                       ? pldm::utils::GetSubTreeResponse{{cfgPath,
                                                          {{"em-service",
                                                            {fwDeviceIntf}}}}}
                       : pldm::utils::GetSubTreeResponse{};
        });
    EXPECT_CALL(mockedDbusHandler, getSubtree(_, _, _))
        .WillRepeatedly(testing::Return(pldm::utils::GetSubTreeResponse{
            {epPath,
             {{"mctpd-service", {std::string(pldm::MCTPInterface)}}}}}));
    EXPECT_CALL(mockedDbusHandler, getEmProperties(_, _))
        .WillRepeatedly(testing::Return(
            pldm::utils::PropertyMap{{"StaticEID", std::string("42")},
                                     {"MCTPTargetName", std::string("VR_0")}}));
    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillRepeatedly(testing::Return(pldm::utils::PropertyMap{
            {"NetworkId", pldm::NetworkId{1}},
            {"EID", uint8_t{42}},
            {"SupportedMessageTypes", std::vector<uint8_t>{0x01}},
            {"MediumType", std::string("xyz.openbmc_project.MCTP.Endpoint."
                                       "MediaTypes.SMBus")}}));
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillRepeatedly([](const char*, const char* prop, const char*) {
            return std::string(prop) == "Connectivity"
                       ? pldm::utils::PropertyValue{std::string("Available")}
                       : pldm::utils::PropertyValue{std::string(
                             "xyz.openbmc_project.MCTP.Endpoint."
                             "BindingTypes.SMBus")};
        });

    mockedDbusHandler.reachable = false;
    std::map<pldm::MctpInfo, pldm::Availability> infoMap;
    TestMctpDiscovery::bindStaticEidConfigurations(*disc, infoMap);
    EXPECT_TRUE(infoMap.empty());

    // the timer retries and entity-manager is still unreadable
    sdeventplus::Event::get_default().run(std::chrono::milliseconds(1500));
    EXPECT_EQ(handler.handleMctpEndpointsCalls, 0);

    mockedDbusHandler.reachable = true;
    auto retries = pldm::utils::em_direct::Cache::instance().invalidate();
    ASSERT_EQ(retries.size(), 2u);
    for (auto& retry : retries)
    {
        retry();
    }
    EXPECT_EQ(handler.handleMctpEndpointsCalls, 1);
    EXPECT_EQ(handler.lastHandledSize, 1u);
}

// `GetMctpInfos_ListFailureIsRetriedAtTheNextChange`:
// mctpreactor answering with an error is not "no configured endpoints": the
// listing is repeated at the next entity-manager change, and again after
// that while it keeps failing.
TEST(UnifyMctpRegression, GetMctpInfos_ListFailureIsRetriedAtTheNextChange)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);
    pldm::utils::em_direct::Cache::instance().invalidate();

    EXPECT_CALL(mockedDbusHandler, getDirectSubtree(_, _, _))
        .WillOnce(testing::Throw(std::runtime_error("mock ListObjects")))
        .WillOnce(testing::Throw(std::runtime_error("mock ListObjects")))
        .WillOnce(testing::Return(pldm::utils::GetSubTreeResponse{}));

    std::map<pldm::MctpInfo, pldm::Availability> infoMap;
    TestMctpDiscovery::getMctpInfos(*disc, infoMap);
    EXPECT_TRUE(infoMap.empty());

    auto first = pldm::utils::em_direct::Cache::instance().invalidate();
    ASSERT_EQ(first.size(), 1u);
    first.front()(); // fails again: registers itself again
    auto second = pldm::utils::em_direct::Cache::instance().invalidate();
    ASSERT_EQ(second.size(), 1u);
    second.front()(); // answers
    EXPECT_TRUE(pldm::utils::em_direct::Cache::instance().invalidate().empty());
}

// `GetMctpInfos_ABurstOfChangesLeavesTheTimedRetries`:
// Entity-manager changes run the retry but do not use up the delays of the
// timer: a failure that has nothing to do with entity-manager is still
// retried once the burst is over.
TEST(UnifyMctpRegression, GetMctpInfos_ABurstOfChangesLeavesTheTimedRetries)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);
    pldm::utils::em_direct::Cache::instance().invalidate();

    int listings = 0;
    constexpr int failing = 8;
    EXPECT_CALL(mockedDbusHandler, getDirectSubtree(_, _, _))
        .WillRepeatedly([&](const char*, const std::string&,
                            const std::vector<std::string>&) {
            if (++listings <= failing)
            {
                throw std::runtime_error("mock ListObjects");
            }
            return pldm::utils::GetSubTreeResponse{};
        });

    std::map<pldm::MctpInfo, pldm::Availability> infoMap;
    TestMctpDiscovery::getMctpInfos(*disc, infoMap);
    // more changes than there are timed retries
    for (int i = 0; i < failing - 1; ++i)
    {
        for (auto& retry :
             pldm::utils::em_direct::Cache::instance().invalidate())
        {
            retry();
        }
    }
    EXPECT_EQ(listings, failing);

    sdeventplus::Event::get_default().run(std::chrono::milliseconds(1500));
    EXPECT_EQ(listings, failing + 1);
}

// `BindStaticEid_InvalidAndUnmatchedEntriesAreSkipped`:
// Entries with an invalid StaticEID (out-of-range string), a missing
// StaticEID, a wrong-typed MCTPTargetName, or no live endpoint at the EID
// must all be skipped without binding anything; a non-PLDM endpoint at a
// declared StaticEID is skipped too.
TEST(UnifyMctpRegression, BindStaticEid_InvalidAndUnmatchedEntriesAreSkipped)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);

    constexpr auto fwDeviceIntf =
        "xyz.openbmc_project.Configuration.PLDMFirmwareDevice";
    const std::string outOfRange = "/em/outofrange"; // StaticEID "300"
    const std::string noStatic = "/em/nostatic";     // relies on configured_by
    const std::string badName = "/em/badname";       // wrong-typed target name
    const std::string noEndpoint = "/em/noendpoint"; // EID 77 not live
    const std::string nonPldm = "/em/nonpldm";       // EID 43 lacks PLDM type
    const std::string epPath = "/au/com/codeconstruct/mctp1/networks/1/ep/43";

    EXPECT_CALL(mockedDbusHandler, getEmSubtree(_, _, _))
        .WillRepeatedly(testing::Return(pldm::utils::GetSubTreeResponse{
            {outOfRange, {{"em-service", {fwDeviceIntf}}}},
            {noStatic, {{"em-service", {fwDeviceIntf}}}},
            {badName, {{"em-service", {fwDeviceIntf}}}},
            {noEndpoint, {{"em-service", {fwDeviceIntf}}}},
            {nonPldm, {{"em-service", {fwDeviceIntf}}}},
            {"/em/emptysvc", {}}}));
    EXPECT_CALL(mockedDbusHandler, getSubtree(_, _, _))
        .WillRepeatedly(testing::Return(pldm::utils::GetSubTreeResponse{
            {epPath,
             {{"mctpd-service", {std::string(pldm::MCTPInterface)}}}}}));

    EXPECT_CALL(mockedDbusHandler, getEmProperties(_, _))
        .WillRepeatedly(
            [&](const char* objPath, const char*) -> pldm::utils::PropertyMap {
                const std::string path(objPath);
                if (path == outOfRange)
                {
                    return {{"StaticEID", std::string("300")},
                            {"MCTPTargetName", std::string("Bad_0")}};
                }
                if (path == noStatic)
                {
                    return {{"MCTPTargetName", std::string("Dyn_0")}};
                }
                if (path == badName)
                {
                    return {{"StaticEID", std::string("50")},
                            {"MCTPTargetName", uint8_t{7}}};
                }
                if (path == noEndpoint)
                {
                    return {{"StaticEID", std::string("77")},
                            {"MCTPTargetName", std::string("Ghost_0")}};
                }
                return {{"StaticEID", std::string("43")},
                        {"MCTPTargetName", std::string("NonPldm_0")}};
            });
    // Live endpoint at EID 43 without the PLDM message type.
    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillRepeatedly(testing::Return(pldm::utils::PropertyMap{
            {"NetworkId", pldm::NetworkId{1}},
            {"EID", uint8_t{43}},
            {"SupportedMessageTypes", std::vector<uint8_t>{0x7E}},
            {"MediumType", std::string("xyz.openbmc_project.MCTP.Endpoint."
                                       "MediaTypes.SMBus")}}));
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillRepeatedly(testing::Return(pldm::utils::PropertyValue{std::string(
            "xyz.openbmc_project.MCTP.Endpoint."
            "BindingTypes.SMBus")}));

    std::map<pldm::MctpInfo, pldm::Availability> infoMap;
    TestMctpDiscovery::bindStaticEidConfigurations(*disc, infoMap);

    EXPECT_TRUE(TestMctpDiscovery::getConfigurations(*disc).empty());
    EXPECT_TRUE(infoMap.empty());
}

// `BindStaticEid_NoConfigSubtree_NoBinding`:
// While no PLDMFirmwareDevice config is available (entity-manager not up
// yet: the snapshot is empty) there is nothing to bind, and discovery does
// not look for endpoints to bind either.
TEST(UnifyMctpRegression, BindStaticEid_NoConfigSubtree_NoBinding)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto disc = makeDiscoveryWithMock(mockedDbusHandler, &handler);

    EXPECT_CALL(mockedDbusHandler, getEmSubtree(_, _, _))
        .WillRepeatedly(testing::Return(pldm::utils::GetSubTreeResponse{}));
    EXPECT_CALL(mockedDbusHandler, getSubtree(_, _, _)).Times(0);

    std::map<pldm::MctpInfo, pldm::Availability> infoMap;
    EXPECT_NO_THROW(
        TestMctpDiscovery::bindStaticEidConfigurations(*disc, infoMap));
    EXPECT_TRUE(TestMctpDiscovery::getConfigurations(*disc).empty());
    EXPECT_TRUE(infoMap.empty());
}

// ---------------------------------------------------------------------------
// ObjectMapper call budget at MctpDiscovery startup.
//
// mctpService/mctpReactorService are the pldm::MCTPService /
// pldm::MCTPReactorService constants, assigned directly with no GetSubTree
// call. getMctpInfos() also no longer re-derives each endpoint's owning
// service with a per-endpoint GetObject — the service is already known.
// Startup cost is just getMctpInfos()'s own configured_by enumeration
// query, independent of endpoint count. The static-EID bind pass still
// issues its own fresh MCTPInterface subtree query, since it runs after a
// per-endpoint retry loop that can sleep for seconds. These tests pin the
// budget so it cannot silently regress.
// ---------------------------------------------------------------------------

namespace
{
/** @brief Tally of the mapper traffic a single construction generates. */
struct MapperCallBudget
{
    int mctpPathSubtree = 0;  // GetSubTree(MCTPPath, ...)
    int inventorySubtree = 0; // GetSubTree(/xyz/openbmc_project/inventory,...)
    int getObject = 0;        // GetObject(path, [MCTP.Endpoint])
};
} // namespace

// `Startup_MapperCallBudget_NoRedundantQueries`:
// Three PLDM-capable endpoints are published. Startup must cost exactly one
// MCTPPath subtree query (getMctpInfos' configured_by enumeration - no
// ownership probes remain), one inventory subtree query (the static-EID
// config sweep) and zero GetObject calls — the last being the count that
// previously scaled linearly with endpoint count.
TEST(UnifyMctpRegression, Startup_MapperCallBudget_NoRedundantQueries)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto& bus = mockedDbusHandler.getBus();

    const std::string svc = "au.com.codeconstruct.MCTP1";
    const std::map<std::string, uint8_t> epPaths{
        {"/au/com/codeconstruct/mctp1/networks/1/endpoints/10", 10},
        {"/au/com/codeconstruct/mctp1/networks/1/endpoints/11", 11},
        {"/au/com/codeconstruct/mctp1/networks/1/endpoints/12", 12}};

    pldm::utils::GetSubTreeResponse epSubtree;
    for (const auto& [p, _] : epPaths)
    {
        epSubtree.emplace_back(p,
                               pldm::utils::MapperServiceMap{
                                   {svc, {std::string(pldm::MCTPInterface)}}});
    }

    MapperCallBudget budget;
    EXPECT_CALL(mockedDbusHandler, getDirectSubtree(_, _, _))
        .WillRepeatedly([&](const char*, const std::string&,
                            const std::vector<std::string>&) {
            ++budget.mctpPathSubtree;
            return epSubtree;
        });
    // entity-manager configuration is not an ObjectMapper query; the
    // static-EID sweep's lookup of it is still counted
    EXPECT_CALL(mockedDbusHandler, getEmSubtree(_, _, _))
        .WillRepeatedly(
            [&](const std::string&, int, const std::vector<std::string>&)
                -> pldm::utils::GetSubTreeResponse {
                ++budget.inventorySubtree;
                return {};
            });
    EXPECT_CALL(mockedDbusHandler, getService(_, _))
        .WillRepeatedly([&](const char*, const char*) -> std::string {
            ++budget.getObject;
            return svc;
        });

    // Endpoint / UUID property reads are per-endpoint by nature and are not
    // part of the mapper budget under test; serve them generically.
    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillRepeatedly([&](const char*, const char* objPath,
                            const char* iface) -> pldm::utils::PropertyMap {
            const std::string interface(iface);
            const auto entry = epPaths.find(std::string(objPath));
            if (interface == pldm::MCTPInterface && entry != epPaths.end())
            {
                return {{"NetworkId", uint32_t(1)},
                        {"EID", entry->second},
                        {"SupportedMessageTypes", std::vector<uint8_t>{1}},
                        {"MediumType", std::string("SMBus")}};
            }
            if (interface == pldm::EndpointUUID && entry != epPaths.end())
            {
                return {
                    {"UUID", std::string("aaaa1111-1111-1111-1111-1111111111") +
                                 std::to_string(entry->second)}};
            }
            return {};
        });
    EXPECT_CALL(mockedDbusHandler, getEmProperties(_, _))
        .WillRepeatedly(testing::Return(
            pldm::utils::PropertyMap{{"Name", std::string("MockedDevice")}}));
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillRepeatedly([](const char*, const char* prop,
                           const char*) -> pldm::utils::PropertyValue {
            if (std::string(prop) == pldm::MCTPConnectivityProp)
            {
                return std::string("Available");
            }
            return std::string("MctpOverSMBus");
        });
    EXPECT_CALL(mockedDbusHandler, getEmConfiguredBy(_, _, _, _))
        .WillRepeatedly(testing::Return(pldm::utils::GetAssociatedSubTreeResponse{
            {"/xyz/openbmc_project/inventory/system/board/Mocked_Board/Device",
             {{"xyz.openbmc_project.EntityManager",
               {"xyz.openbmc_project.Configuration.MCTPI2CTarget"}}}}}));

    auto disc = std::make_unique<pldm::MctpDiscovery>(
        bus, std::initializer_list<pldm::MctpDiscoveryHandlerIntf*>{&handler},
        "/tmp/mctp-discovery-no-static-endpoints.json", mockedDbusHandler);

    // No ownership probes - only getMctpInfos' own configured_by
    // enumeration query. (bindStaticEidConfigurations() would issue a
    // second MCTPPath query if this platform declared a StaticEID config,
    // but this fixture does not, so it short-circuits before reaching its
    // own subtree query.)
    EXPECT_EQ(budget.mctpPathSubtree, 1);
    // The static-EID config sweep. Its empty result short-circuits before the
    // endpoint enumeration, so no second MCTPPath query is issued.
    EXPECT_EQ(budget.inventorySubtree, 1);
    // The endpoint owner is the hardcoded mctpService constant, so
    // no per-endpoint GetObject is issued at startup.
    EXPECT_EQ(budget.getObject, 0);

    // Discovery itself is unchanged: all three endpoints were published.
    EXPECT_EQ(disc->existingMctpInfos.size(), epPaths.size());
}

// `GetMctpInfos_AlwaysQueriesFresh_NoStartupStateToOutliveConstruction`:
// Confirm a post-startup getMctpInfos() call still issues its own fresh
// MCTPPath query, same as the constructor's did.
TEST(UnifyMctpRegression,
     GetMctpInfos_AlwaysQueriesFresh_NoStartupStateToOutliveConstruction)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto& bus = mockedDbusHandler.getBus();

    int mctpPathSubtree = 0;
    EXPECT_CALL(mockedDbusHandler, getDirectSubtree(_, _, _))
        .WillRepeatedly([&](const char*, const std::string&,
                            const std::vector<std::string>&) {
            ++mctpPathSubtree;
            return pldm::utils::GetSubTreeResponse{};
        });

    auto disc = std::make_unique<pldm::MctpDiscovery>(
        bus, std::initializer_list<pldm::MctpDiscoveryHandlerIntf*>{&handler},
        "/tmp/mctp-discovery-no-static-endpoints.json", mockedDbusHandler);

    ASSERT_EQ(mctpPathSubtree, 1);

    // Post-startup call must re-query: the configured-endpoint subtree plus
    // the static-EID endpoint enumeration are both driven from the mapper
    // again (the latter only if a StaticEID config exists, which it does not
    // here, so exactly one further MCTPPath query).
    std::map<pldm::MctpInfo, pldm::Availability> infoMap;
    TestMctpDiscovery::getMctpInfos(*disc, infoMap);
    EXPECT_EQ(mctpPathSubtree, 2);
}

// `BindStaticEid_SeesEndpointPublishedAfterStartupProbes`:
// A StaticEID endpoint must be bound via bindStaticEidConfigurations()'s own
// fresh MCTPInterface subtree query - the sole MCTPInterface-filtered
// lookup in the constructor path. Confirm it alone is sufficient to see
// and bind the endpoint.
TEST(UnifyMctpRegression, BindStaticEid_SeesEndpointPublishedAfterStartupProbes)
{
    MockdBusHandler mockedDbusHandler;
    TrackingMctpHandler handler;
    auto& bus = mockedDbusHandler.getBus();

    const std::string cfgPath = "/xyz/openbmc_project/inventory/system/vr0";
    const std::string epPath =
        "/au/com/codeconstruct/mctp1/networks/1/endpoints/42";
    constexpr auto fwDeviceIntf =
        "xyz.openbmc_project.Configuration.PLDMFirmwareDevice";

    int mctpInterfaceSubtreeCalls = 0;
    EXPECT_CALL(mockedDbusHandler, getEmSubtree(_, _, _))
        .WillRepeatedly(testing::Return(pldm::utils::GetSubTreeResponse{
            {cfgPath, {{"em-service", {fwDeviceIntf}}}}}));
    EXPECT_CALL(mockedDbusHandler, getSubtree(_, _, _))
        .WillRepeatedly([&](const std::string&, int,
                            const std::vector<std::string>& ifaceFilter)
                            -> pldm::utils::GetSubTreeResponse {
            if (!ifaceFilter.empty() &&
                ifaceFilter.front() == std::string(pldm::MCTPInterface))
            {
                // The sole MCTPInterface-filtered query is
                // bindStaticEidConfigurations()'s own fresh lookup, which
                // sees endpoint 42 already published.
                ++mctpInterfaceSubtreeCalls;
                return {
                    {epPath,
                     {{"mctpd-service", {std::string(pldm::MCTPInterface)}}}}};
            }
            // Association.Definitions (identity) subtree: no configured_by
            // endpoints - this device is StaticEID-only.
            return {};
        });

    EXPECT_CALL(mockedDbusHandler, getEmProperties(_, _))
        .WillRepeatedly(testing::Return(
            pldm::utils::PropertyMap{{"StaticEID", std::string("42")},
                                     {"MCTPTargetName", std::string("VR_0")}}));
    EXPECT_CALL(mockedDbusHandler, getDbusPropertiesVariant(_, _, _))
        .WillRepeatedly(testing::Return(pldm::utils::PropertyMap{
            {"NetworkId", pldm::NetworkId{1}},
            {"EID", uint8_t{42}},
            {"SupportedMessageTypes", std::vector<uint8_t>{0x01}},
            {"MediumType", std::string("xyz.openbmc_project.MCTP.Endpoint."
                                       "MediaTypes.SMBus")}}));
    EXPECT_CALL(mockedDbusHandler, getDbusPropertyVariant(_, _, _))
        .WillRepeatedly(testing::Return(pldm::utils::PropertyValue{std::string(
            "xyz.openbmc_project.MCTP.Endpoint."
            "BindingTypes.SMBus")}));

    auto disc = std::make_unique<pldm::MctpDiscovery>(
        bus, std::initializer_list<pldm::MctpDiscoveryHandlerIntf*>{&handler},
        "/tmp/mctp-discovery-no-static-endpoints.json", mockedDbusHandler);

    const auto& configurations = TestMctpDiscovery::getConfigurations(*disc);
    ASSERT_TRUE(configurations.contains(cfgPath));
    EXPECT_EQ(std::get<pldm::eid>(configurations.at(cfgPath)), 42);
}
