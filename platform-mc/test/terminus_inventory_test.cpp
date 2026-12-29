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

// Inventory and Entity Manager lookups of Terminus, run against an
// in-memory mapper/property model instead of a bus. The binary is built with
// MOCK_DBUS_ASYNC_UTILS, so the co_await D-Bus helpers call the
// dbusAsyncMock hooks inline.

#include "common/dBusAsyncUtils.hpp"
#include "common/shared_mem_manager.hpp"
#include "common/types.hpp"
#include "common/utils.hpp"
#include "oem/nvidia/platform-mc/derived_sensor/switchBandwidthSensor.hpp"
#include "oem/nvidia/platform-mc/oem_nvidia.hpp"
#include "platform-mc/terminus.hpp"
#include "platform-mc/terminus_manager.hpp"
#include "test/test_instance_id.hpp"

#include <endian.h>

#include <sdbusplus/exception.hpp>
#include <sdbusplus/test/sdbus_mock.hpp>
#include <sdeventplus/event.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <format>
#include <map>
#include <memory>
#include <ranges>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

namespace pldm::utils
{

/** @brief In-memory object mapper and property store.
 *
 *  Interfaces are keyed by object path, owning service and interface name.
 *  As in the mapper, GetSubTree and GetObject list each service that
 *  implements a requested interface (any, if none is requested) with all of
 *  its interfaces, and GetSubTree leaves out the root path. Property reads
 *  and GetAll must name the owning service, as on a real bus. A missing
 *  property reads as a default variant, so coGetDbusProperty returns T{}, as
 *  it does when Get fails.
 */
class FakeInventory
{
  public:
    void addInterface(const std::string& path, const std::string& interface,
                      const PropertyMap& properties,
                      const std::string& service = entityManagerService)
    {
        objects[{path, service, interface}] = properties;
    }

    void clear()
    {
        objects.clear();
    }

    GetSubTreeResponse getSubTree(const std::string& root,
                                  const dbus::Interfaces& interfaces) const
    {
        const std::string prefix = root + "/";
        return collect(
            [&prefix](const std::string& path) {
                return path.starts_with(prefix);
            },
            interfaces);
    }

    MapperServiceMap getObject(const std::string& objPath,
                               const dbus::Interfaces& interfaces) const
    {
        auto response = collect(
            [&objPath](const std::string& path) { return path == objPath; },
            interfaces);
        return response.empty() ? MapperServiceMap{} : response.front().second;
    }

    PropertyValue getProperty(const std::string& service,
                              const std::string& path,
                              const std::string& interface,
                              const std::string& property) const
    {
        auto it = objects.find({path, service, interface});
        if (it == objects.end() || !it->second.contains(property))
        {
            return {};
        }
        return it->second.at(property);
    }

    PropertyMap getAll(const std::string& service, const std::string& path,
                       const std::string& interface) const
    {
        auto it = objects.find({path, service, interface});
        if (it == objects.end())
        {
            throw sdbusplus::exception::SdBusError(EIO, "fake GetAll");
        }
        return it->second;
    }

  private:
    struct Key
    {
        std::string path;
        std::string service;
        std::string interface;

        auto operator<=>(const Key&) const = default;
    };

    template <typename PathFilter>
    GetSubTreeResponse collect(PathFilter wantPath,
                               const dbus::Interfaces& interfaces) const
    {
        std::map<std::string, std::map<std::string, dbus::Interfaces>> owners;
        for (const auto& [key, properties] : objects)
        {
            if (wantPath(key.path))
            {
                owners[key.path][key.service].push_back(key.interface);
            }
        }

        GetSubTreeResponse response;
        for (auto& [path, services] : owners)
        {
            MapperServiceMap serviceMap;
            for (auto& [service, serviceInterfaces] : services)
            {
                if (interfaces.empty() ||
                    std::ranges::find_first_of(serviceInterfaces, interfaces) !=
                        serviceInterfaces.end())
                {
                    serviceMap.emplace_back(service,
                                            std::move(serviceInterfaces));
                }
            }
            if (!serviceMap.empty())
            {
                response.emplace_back(path, std::move(serviceMap));
            }
        }
        return response;
    }

    std::map<Key, PropertyMap> objects;
};

FakeInventory& fakeInventory()
{
    static FakeInventory inventory;
    return inventory;
}

/** @brief Stands in for DBusHandler in the sources included below: GetAll
 *         and GetSubTree are served from fakeInventory() and getBus()
 *         returns a mocked bus.
 */
class InventoryTestDBusHandler : public DBusHandler
{
  public:
    static sdbusplus::bus_t& getBus()
    {
        static testing::NiceMock<sdbusplus::SdBusMock> sdbusMock;
        static auto bus = sdbusplus::get_mocked_new(&sdbusMock);
        return bus;
    }

    PropertyMap getDbusPropertiesVariant(
        const char* serviceName, const char* objPath,
        const char* dbusInterface) const override
    {
        return fakeInventory().getAll(serviceName, objPath, dbusInterface);
    }

    GetSubTreeResponse getSubtree(
        const std::string& path, int /*depth*/,
        const std::vector<std::string>& ifaceList) const override
    {
        return fakeInventory().getSubTree(path, ifaceList);
    }

    GetSubTreeResponse getEmSubtree(
        const std::string& path, int /*depth*/,
        const std::vector<std::string>& ifaceList) const override
    {
        // entity-manager's objects only, as getEmProperties reads them
        GetSubTreeResponse emOnly;
        for (auto& [objPath, services] :
             fakeInventory().getSubTree(path, ifaceList))
        {
            std::erase_if(services, [](const auto& service) {
                return service.first != entityManagerService;
            });
            if (!services.empty())
            {
                emOnly.emplace_back(objPath, std::move(services));
            }
        }
        return emOnly;
    }

    PropertyMap getEmProperties(const char* objPath,
                                const char* interface) const override
    {
        return fakeInventory().getAll(entityManagerService, objPath, interface);
    }

    bool emReachable() const override
    {
        return true;
    }
};

} // namespace pldm::utils

// The meson target leaves these two sources out and builds them here. Their
// headers are included above, so only the .cpp bodies see the substitution.
#define DBusHandler InventoryTestDBusHandler
#include "oem/nvidia/platform-mc/derived_sensor/switchBandwidthSensor.cpp" // NOLINT(bugprone-suspicious-include)
#include "platform-mc/terminus.cpp" // NOLINT(bugprone-suspicious-include)
#undef DBusHandler

namespace
{

using namespace pldm::platform_mc;
using pldm::platform_mc::oem_nvidia::InventoryManager;
namespace dbusAsyncMock = pldm::utils::dbusAsyncMock;
using std::chrono::milliseconds;
using std::chrono::seconds;

constexpr uint8_t localEid = 0x08;

class TerminusInventoryTest : public testing::Test
{
  protected:
    TerminusInventoryTest() :
        event(sdeventplus::Event::get_default()),
        reqHandler(nullptr, event, instanceIdDb, false, seconds(1), 2,
                   milliseconds(100)),
        terminusManager(event, reqHandler, instanceIdDb, termini, localEid,
                        nullptr)
    {}

    void SetUp() override
    {
        dbusAsyncMock::getSubTree = [](const std::string& path, int,
                                       const pldm::dbus::Interfaces& ifaces) {
            return pldm::utils::fakeInventory().getSubTree(path, ifaces);
        };
        dbusAsyncMock::getServiceMap =
            [](const std::string& path, const pldm::dbus::Interfaces& ifaces) {
                return pldm::utils::fakeInventory().getObject(path, ifaces);
            };
        dbusAsyncMock::getProperty =
            [](const std::string& path, const std::string& property,
               const std::string& interface, const std::string& service) {
                return pldm::utils::fakeInventory().getProperty(
                    service, path, interface, property);
            };
    }

    void TearDown() override
    {
        dbusAsyncMock::reset();
        inventory.clear();
    }

    pldm::utils::FakeInventory& inventory = pldm::utils::fakeInventory();
    sdeventplus::Event event;
    TestInstanceIdDb instanceIdDb;
    pldm::requester::Handler<pldm::requester::Request> reqHandler;
    std::map<pldm::tid_t, std::shared_ptr<Terminus>> termini;
    TerminusManager terminusManager;
};

TEST_F(TerminusInventoryTest, emSubtreeOfTheTestHandlerSkipsOtherOwners)
{
    constexpr auto intf = "xyz.openbmc_project.Configuration.NvDevice";
    const std::string root = "/xyz/openbmc_project/inventory";
    pldm::utils::fakeInventory().clear();
    pldm::utils::fakeInventory().addInterface(root + "/system/Other", intf, {},
                                              "xyz.openbmc_project.Other");
    pldm::utils::InventoryTestDBusHandler handler;
    EXPECT_TRUE(handler.getEmSubtree(root, 0, {intf}).empty());

    pldm::utils::fakeInventory().addInterface(root + "/system/Dev", intf, {});
    const auto found = handler.getEmSubtree(root, 0, {intf});
    ASSERT_EQ(found.size(), 1u);
    EXPECT_EQ(found.front().first, root + "/system/Dev");
}

TEST_F(TerminusInventoryTest, getSensorAuxNameFromEMTakesTheConfigsOfTheEid)
{
    std::string uuid("00000000-0000-0000-0000-000000000215a");
    Terminus terminus(0x26, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    const std::string rootPath =
        "/xyz/openbmc_project/inventory/system/chassis/cov215a";
    const std::string boardPath =
        "/xyz/openbmc_project/inventory/system/board/cov215a";

    inventory.addInterface(rootPath + "/aux_match",
                           "xyz.openbmc_project.Configuration.SensorAuxName",
                           {{"SensorId", uint64_t{0x5600}},
                            {"AuxNames", std::vector<std::string>{"Port 0"}},
                            {"ParentObjPath", boardPath},
                            {"EID", uint64_t{0x46}}});
    inventory.addInterface(rootPath + "/aux_eid_mismatch",
                           "xyz.openbmc_project.Configuration.SensorAuxName",
                           {{"SensorId", uint64_t{0x5603}},
                            {"AuxNames", std::vector<std::string>{"WrongEid"}},
                            {"ParentObjPath", rootPath},
                            {"EID", uint64_t{0x47}}});
    inventory.addInterface(rootPath + "/aux_no_filter",
                           "xyz.openbmc_project.Configuration.SensorAuxName",
                           {{"SensorId", uint64_t{0x5604}},
                            {"AuxNames", std::vector<std::string>{"NoFilter"}},
                            {"ParentObjPath", rootPath}});
    // A zero EID matches any device; Bus and Address no longer pick a
    // device.
    inventory.addInterface(
        rootPath + "/aux_zero_filter",
        "xyz.openbmc_project.Configuration.SensorAuxName",
        {{"SensorId", uint64_t{0x5605}},
         {"AuxNames", std::vector<std::string>{"ZeroFilter"}},
         {"ParentObjPath", rootPath},
         {"Bus", uint64_t{92}},
         {"Address", uint64_t{0x57}},
         {"EID", uint64_t{0}}});

    stdexec::sync_wait(terminus.getSensorAuxNameFromEM(0x46, rootPath));
    ASSERT_TRUE(terminus.sensorAuxNameOverwriteTbl.contains(0x5600));
    EXPECT_FALSE(terminus.sensorAuxNameOverwriteTbl.contains(0x5603));
    EXPECT_TRUE(terminus.sensorAuxNameOverwriteTbl.contains(0x5604));
    EXPECT_TRUE(terminus.sensorAuxNameOverwriteTbl.contains(0x5605));

    // The matching entry keeps its names and its ParentObjPath.
    const auto& [auxNames, parentPath] =
        terminus.sensorAuxNameOverwriteTbl.at(0x5600);
    EXPECT_EQ((pldm::platform_mc::AuxiliaryNames{{{"en", "Port 0"}}}),
              auxNames);
    EXPECT_EQ(boardPath, parentPath);
}

TEST_F(TerminusInventoryTest,
       getSensorAuxNameFromEMSkipsEntriesMissingMandatoryPropertiesCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000216");
    Terminus terminus(0x27, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    const std::string rootPath =
        "/xyz/openbmc_project/inventory/system/chassis/cov216";

    inventory.addInterface(
        rootPath + "/missing_sensor_id",
        "xyz.openbmc_project.Configuration.SensorAuxName",
        {{"AuxNames", std::vector<std::string>{"MissingSensorId"}},
         {"ParentObjPath", rootPath}});
    inventory.addInterface(
        rootPath + "/missing_aux_names",
        "xyz.openbmc_project.Configuration.SensorAuxName",
        {{"SensorId", uint64_t{0x5611}}, {"ParentObjPath", rootPath}});
    inventory.addInterface(
        rootPath + "/valid", "xyz.openbmc_project.Configuration.SensorAuxName",
        {{"SensorId", uint64_t{0x5612}},
         {"AuxNames", std::vector<std::string>{"ValidAux"}},
         {"ParentObjPath", rootPath}});

    stdexec::sync_wait(terminus.getSensorAuxNameFromEM(0, rootPath));
    EXPECT_FALSE(terminus.sensorAuxNameOverwriteTbl.contains(0x5611));
    EXPECT_TRUE(terminus.sensorAuxNameOverwriteTbl.contains(0x5612));
    EXPECT_EQ(1U, terminus.sensorAuxNameOverwriteTbl.size());
}

TEST_F(TerminusInventoryTest,
       getPortInfoFromEMRejectsMalformedAssociationCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000218");
    Terminus terminus(0x29, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    const std::string rootPath =
        "/xyz/openbmc_project/inventory/system/chassis/cov218";
    const std::string portType =
        "xyz.openbmc_project.Inventory.Decorator.PortInfo.PortType."
        "BidirectionalPort";
    const std::string portProtocol =
        "xyz.openbmc_project.Inventory.Decorator.PortInfo.PortProtocol.NVLink";

    inventory.addInterface(
        rootPath + "/port_bad",
        "xyz.openbmc_project.Configuration.SensorPortInfo",
        {{"SensorId", uint64_t{0x5701}},
         {"MaxSpeedMBps", uint64_t{16000}},
         {"PortType", portType},
         {"PortProtocol", portProtocol},
         {"Association", std::vector<std::string>{"only", "two"}}});

    auto rc = stdexec::sync_wait(terminus.getPortInfoFromEM(rootPath));
    ASSERT_TRUE(rc.has_value());
    EXPECT_EQ(PLDM_FAILED, std::get<0>(*rc));
    EXPECT_TRUE(terminus.sensorPortInfoOverwriteTbl.empty());

    // A well-formed (forward, reverse, path) triplet is accepted.
    const std::string goodRootPath = rootPath + "_good";
    inventory.addInterface(
        goodRootPath + "/port",
        "xyz.openbmc_project.Configuration.SensorPortInfo",
        {{"SensorId", uint64_t{0x5702}},
         {"MaxSpeedMBps", uint64_t{16000}},
         {"PortType", portType},
         {"PortProtocol", portProtocol},
         {"Association",
          std::vector<std::string>{"connected_to", "connecting", rootPath}}});

    rc = stdexec::sync_wait(terminus.getPortInfoFromEM(goodRootPath));
    ASSERT_TRUE(rc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*rc));
    ASSERT_TRUE(terminus.sensorPortInfoOverwriteTbl.contains(0x5702));
    const auto& [type, protocol, maxSpeed, associations] =
        terminus.sensorPortInfoOverwriteTbl.at(0x5702);
    EXPECT_EQ(pldm::platform_mc::PortType::BidirectionalPort, type);
    EXPECT_EQ(portProtocol, protocol);
    EXPECT_EQ(16000U, maxSpeed);
    ASSERT_EQ(1U, associations.size());
    EXPECT_EQ("connected_to", associations[0].forward);
    EXPECT_EQ("connecting", associations[0].reverse);
    EXPECT_EQ(rootPath, associations[0].path);
}

TEST_F(TerminusInventoryTest, loadDeviceRecordAddsPortsToSensorPortInfo)
{
    std::string uuid("00000000-0000-0000-0000-00000000021D");
    Terminus terminus(0x2E, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    const std::string rootPath =
        "/xyz/openbmc_project/inventory/system/chassis/cov21D";
    const std::string portProtocol =
        "xyz.openbmc_project.Inventory.Decorator.PortInfo.PortProtocol.NVLink";
    const std::string switchPath =
        "/xyz/openbmc_project/inventory/system/fabrics/Switch_0";
    inventory.addInterface(
        rootPath + "/port0", "xyz.openbmc_project.Configuration.SensorPortInfo",
        {{"SensorId", uint64_t{0x5801}},
         {"MaxSpeedMBps", uint64_t{16000}},
         {"PortType", std::string("xyz.openbmc_project.Inventory.Decorator."
                                  "PortInfo.PortType.DownstreamPort")},
         {"PortProtocol", portProtocol},
         {"Association",
          std::vector<std::string>{"connected_to", "connecting", switchPath}}});

    pldm::em_device::PldmDevice record;
    record.ports = {{0x5801, "Port_0"}, {0x5802, "Port_1"}};
    record.networkAdapter = "NIC_0";
    const std::string portsPath = rootPath + "/NetworkAdapters/NIC_0/Ports/";

    auto checkSensorPortInfo = [&](uint64_t recordSpeed, uint64_t infoSpeed) {
        const auto& [type, protocol, maxSpeed, associations] =
            terminus.sensorPortInfoOverwriteTbl.at(0x5801);
        EXPECT_EQ(pldm::platform_mc::PortType::DownstreamPort, type);
        EXPECT_EQ(portProtocol, protocol);
        EXPECT_EQ(infoSpeed, maxSpeed);
        ASSERT_EQ(2U, associations.size());
        EXPECT_EQ("connected_to", associations[0].forward);
        EXPECT_EQ("connecting", associations[0].reverse);
        EXPECT_EQ(switchPath, associations[0].path);
        EXPECT_EQ("associated_port", associations[1].forward);
        EXPECT_EQ("associated_port", associations[1].reverse);
        EXPECT_EQ(portsPath + "Port_0", associations[1].path);

        // A port of the record alone gets the record's defaults.
        const auto& [newType, newProtocol, newSpeed, newAssociations] =
            terminus.sensorPortInfoOverwriteTbl.at(0x5802);
        EXPECT_EQ(pldm::platform_mc::PortType::BidirectionalPort, newType);
        EXPECT_EQ("", newProtocol);
        EXPECT_EQ(recordSpeed, newSpeed);
        ASSERT_EQ(1U, newAssociations.size());
        EXPECT_EQ(portsPath + "Port_1", newAssociations[0].path);
        EXPECT_EQ(2U, terminus.sensorPortInfoOverwriteTbl.size());
    };

    // Without a speed of its own, the record keeps the SensorPortInfo one.
    auto rc = stdexec::sync_wait(terminus.getPortInfoFromEM(rootPath));
    ASSERT_TRUE(rc.has_value());
    ASSERT_EQ(PLDM_SUCCESS, std::get<0>(*rc));
    terminus.loadDeviceRecord(record, rootPath);
    checkSensorPortInfo(0, 16000);

    // With one, its speed applies. getPortInfoFromEM() clears the table, so
    // the record starts again from the SensorPortInfo entry alone.
    record.portMaxSpeed = 400000;
    rc = stdexec::sync_wait(terminus.getPortInfoFromEM(rootPath));
    ASSERT_TRUE(rc.has_value());
    ASSERT_EQ(PLDM_SUCCESS, std::get<0>(*rc));
    terminus.loadDeviceRecord(record, rootPath);
    checkSensorPortInfo(400000, 400000);
}

TEST_F(TerminusInventoryTest, loadDeviceRecordPortsWithoutANetworkAdapter)
{
    std::string uuid("00000000-0000-0000-0000-00000000021E");
    Terminus terminus(0x2F, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    const std::string rootPath =
        "/xyz/openbmc_project/inventory/system/chassis/cov21E";

    pldm::em_device::PldmDevice record;
    record.ports = {{0x5901, "Port_0"}};
    terminus.loadDeviceRecord(record, rootPath);

    // The ports of a device without a NIC are the device's own.
    ASSERT_TRUE(terminus.sensorPortInfoOverwriteTbl.contains(0x5901));
    const auto& associations =
        std::get<3>(terminus.sensorPortInfoOverwriteTbl.at(0x5901));
    ASSERT_EQ(1U, associations.size());
    EXPECT_EQ(rootPath + "/Ports/Port_0", associations[0].path);
}

TEST_F(TerminusInventoryTest, loadDeviceRecordPlacesSensorsByThePlatformPolicy)
{
    std::string uuid("00000000-0000-0000-0000-00000000021F");
    Terminus terminus(0x7A, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    const std::string rootPath =
        "/xyz/openbmc_project/inventory/system/chassis/HGX_ConnectX_0";
    const std::string plugParent =
        "/xyz/openbmc_project/inventory/system/chassis/HGX_OSFP_Board_0";

    pldm::em_device::PldmDevice record;
    record.networkAdapter = "ConnectX_NIC_0";
    record.ports = {{200, "Port_0"}};
    record.auxNames = {
        {5, "HGX_ConnectX_0"},           {200, "Port_0"},
        {300, "HGX_ConnectX_0_Temp_0"},  {400, "CX_NIC_0_Port_0_Voltage_0"},
        {500, "CX_NIC_0_Port_0_Temp_0"}, {700, "CX_NIC_0_Port_0_Plug"}};
    auto parentOf = [&terminus](uint16_t id) {
        return std::get<1>(terminus.sensorAuxNameOverwriteTbl.at(id));
    };

    // Without a policy every sensor belongs to the chassis of the device.
    terminus.loadDeviceRecord(record, rootPath);
    for (uint16_t id : {5, 200, 300, 400, 500, 700})
    {
        EXPECT_EQ(rootPath, parentOf(id)) << id;
    }

    // The link state of a port moves to the network adapter.
    record.linkStateOnNetworkAdapter = true;
    terminus.loadDeviceRecord(record, rootPath);
    EXPECT_EQ(rootPath + "/NetworkAdapters/ConnectX_NIC_0", parentOf(200));
    EXPECT_EQ(rootPath, parentOf(500));

    // Without a network adapter it has nowhere to go.
    record.networkAdapter.clear();
    terminus.loadDeviceRecord(record, rootPath);
    EXPECT_EQ(rootPath, parentOf(200));

    // A PlugParent is kept for the OSFP sensors; the names of the sensors
    // do not place them.
    record.plugParentPath = plugParent;
    terminus.loadDeviceRecord(record, rootPath);
    EXPECT_EQ(plugParent, terminus.plugParentPath);
    for (uint16_t id : {5, 300, 400, 500, 700})
    {
        EXPECT_EQ(rootPath, parentOf(id)) << id;
    }
}

TEST_F(TerminusInventoryTest, plugParentIsTheInventoryOfTheOsfpSensors)
{
    std::string uuid("00000000-0000-0000-0000-000000000221");
    Terminus terminus(0x7C, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    const std::string rootPath =
        "/xyz/openbmc_project/inventory/system/chassis/HGX_ConnectX_0";
    const std::string plugParent =
        "/xyz/openbmc_project/inventory/system/chassis/HGX_OSFP_Board_0";
    const std::vector<uint16_t> osfpTypes{
        PLDM_ENTITY_OSFP, PLDM_ENTITY_LOGICAL | PLDM_ENTITY_OSFP};
    const std::vector<uint16_t> otherTypes{
        PLDM_ENTITY_NETWORK_CONTROLLER, PLDM_ENTITY_ETHERNET,
        PLDM_ENTITY_ADD_IN_CARD, PLDM_ENTITY_QSFP};

    // Sensor 300 has an aux-name config on the chassis, 301 has none.
    pldm::em_device::PldmDevice record;
    record.auxNames = {{300, "HGX_ConnectX_0_Temp_0"}};
    record.plugParentPath = plugParent;
    terminus.loadDeviceRecord(record, rootPath);

    // The PlugParent wins over the aux-name config for an OSFP sensor.
    for (const uint16_t type : osfpTypes)
    {
        EXPECT_EQ(plugParent, terminus.sensorInventoryOverride(300, type))
            << type;
        EXPECT_EQ(plugParent, terminus.sensorInventoryOverride(301, type))
            << type;
    }
    // Other sensors keep their aux-name config, or none.
    for (const uint16_t type : otherTypes)
    {
        EXPECT_EQ(rootPath, terminus.sensorInventoryOverride(300, type))
            << type;
        EXPECT_EQ(std::nullopt, terminus.sensorInventoryOverride(301, type))
            << type;
    }

    // Without a PlugParent the OSFP sensors are like the others.
    record.plugParentPath.clear();
    terminus.loadDeviceRecord(record, rootPath);
    for (const uint16_t type : osfpTypes)
    {
        EXPECT_EQ(rootPath, terminus.sensorInventoryOverride(300, type))
            << type;
        EXPECT_EQ(std::nullopt, terminus.sensorInventoryOverride(301, type))
            << type;
    }
}

TEST_F(TerminusInventoryTest, networkAdapterLinkIsForTheSensorsOfTheNic)
{
    std::string uuid("00000000-0000-0000-0000-000000000220");
    Terminus terminus(0x7B, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    const std::string rootPath =
        "/xyz/openbmc_project/inventory/system/chassis/CX_0";
    const std::vector<uint16_t> nicTypes{
        PLDM_ENTITY_NETWORK_CONTROLLER, PLDM_ENTITY_OSFP,
        PLDM_ENTITY_LOGICAL | PLDM_ENTITY_NETWORK_CONTROLLER,
        PLDM_ENTITY_LOGICAL | PLDM_ENTITY_OSFP};

    // The sensors of the NIC and of its OSFP cage link to the adapter.
    pldm::em_device::PldmDevice record;
    record.auxNames = {{300, "CX_0_Temp_0"}};
    record.networkAdapter = "NIC_0";
    terminus.loadDeviceRecord(record, rootPath);
    const std::string nicPath = rootPath + "/NetworkAdapters/NIC_0";
    EXPECT_EQ(nicPath, terminus.networkAdapterPath);
    for (const uint16_t type : nicTypes)
    {
        EXPECT_EQ((Associations{{"network_adapter", "sensors", nicPath}}),
                  terminus.networkAdapterAssociations(type))
            << type;
    }

    // Those of the ports, of the card and of other cages do not.
    for (const uint16_t type : {PLDM_ENTITY_ETHERNET, PLDM_ENTITY_ADD_IN_CARD,
                                PLDM_ENTITY_CONNECTOR, PLDM_ENTITY_QSFP})
    {
        EXPECT_TRUE(terminus.networkAdapterAssociations(type).empty()) << type;
    }

    // A record without a NetworkAdapter leaves nothing to link to.
    record.networkAdapter.clear();
    terminus.loadDeviceRecord(record, rootPath);
    EXPECT_TRUE(terminus.networkAdapterPath.empty());
    for (const uint16_t type : nicTypes)
    {
        EXPECT_TRUE(terminus.networkAdapterAssociations(type).empty()) << type;
    }
}

constexpr auto platformPath = "/xyz/openbmc_project/inventory/system/platform/";
constexpr auto sensorAuxNameIntf =
    "xyz.openbmc_project.Configuration.SensorAuxName";

/** @brief The chassis object of the device @p name. */
std::string chassisOf(const std::string& name)
{
    return pldm::em_device::chassisRoot + name;
}

/** @brief Publish the NvDevice @p name, with @p eid when given, on the
 *         module @p parent when given. */
void addNvDevice(pldm::utils::FakeInventory& inventory, const std::string& name,
                 std::optional<uint64_t> eid, const std::string& parent = "")
{
    pldm::utils::PropertyMap props{{"Name", name},
                                   {"Kind", std::string("gpu")}};
    if (eid)
    {
        props.emplace("EID", *eid);
    }
    if (!parent.empty())
    {
        props.emplace("ParentChassis", parent);
    }
    inventory.addInterface(platformPath + name, pldm::em_device::nvDeviceIntf,
                           props);
}

/** @brief Publish the PLDMDevice record of the device @p name: sensor 100 is
 *         named "Temp_0" and sensor 101 is port "Port_0" of the NIC
 *         "NIC_0". */
void addPldmRecord(pldm::utils::FakeInventory& inventory,
                   const std::string& name)
{
    const std::string path = platformPath + name + "_PLDM";
    const std::string intf = pldm::em_device::pldmDeviceIntf;
    inventory.addInterface(
        path, intf,
        {{"Name", name + "_PLDM"}, {"NetworkAdapter", std::string("NIC_0")}});
    inventory.addInterface(path, intf + ".SensorAuxNames",
                           {{"Temp_0", uint64_t{100}}});
    inventory.addInterface(path, intf + ".Ports",
                           {{"101", std::string("Port_0")}});
}

/** @brief The NvDevice @p name with @p eid, as findDeviceInventory() returns
 *         it. */
pldm::em_device::Device deviceOf(const std::string& name,
                                 std::optional<uint64_t> eid)
{
    pldm::em_device::Device dev;
    dev.name = name;
    dev.kind = "gpu";
    dev.eid = eid;
    return dev;
}

/** @brief The name of the NvDevice findDeviceInventory() of @p terminus
 *         finds among @p paths, and the objects of it; empty when it finds
 *         none. */
std::pair<std::string, std::vector<std::string>> deviceInventoryOf(
    Terminus& terminus, const std::vector<std::string>& paths)
{
    std::optional<Terminus::DeviceInventory> found =
        terminus.findDeviceInventory(paths);
    if (!found)
    {
        return {};
    }
    return {found->device.name, found->paths};
}

TEST_F(TerminusInventoryTest, loadDeviceConfigsLoadsTheDeviceRecord)
{
    std::string uuid("00000000-0000-0000-0000-000000000230");
    Terminus terminus(0x30, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    const pldm::MctpInfo mctpInfo(0x50, uuid, "usb", 1, std::string("Dev_230"),
                                  "mctp-over-usb", std::nullopt);
    ASSERT_EQ(terminusManager.mapTid(mctpInfo, terminus.getTid()),
              terminus.getTid());

    const std::string chassisPath = chassisOf("Dev_230");
    addPldmRecord(inventory, "Dev_230");
    // SensorAuxName configs of the object are read first with the device's
    // EID: the record replaces the name of sensor 100, sensor 102 keeps its
    // own and the config of another EID is left out.
    inventory.addInterface(chassisPath + "/aux_100", sensorAuxNameIntf,
                           {{"SensorId", uint64_t{100}},
                            {"AuxNames", std::vector<std::string>{"Old"}},
                            {"ParentObjPath", chassisPath}});
    inventory.addInterface(chassisPath + "/aux_102", sensorAuxNameIntf,
                           {{"SensorId", uint64_t{102}},
                            {"AuxNames", std::vector<std::string>{"Kept"}},
                            {"ParentObjPath", chassisPath},
                            {"EID", uint64_t{0x50}}});
    inventory.addInterface(chassisPath + "/aux_103", sensorAuxNameIntf,
                           {{"SensorId", uint64_t{103}},
                            {"AuxNames", std::vector<std::string>{"OtherEid"}},
                            {"ParentObjPath", chassisPath},
                            {"EID", uint64_t{0x51}}});

    stdexec::sync_wait(
        terminus.loadDeviceConfigs(deviceOf("Dev_230", 0x50), chassisPath));

    const auto& auxNames = terminus.sensorAuxNameOverwriteTbl;
    EXPECT_EQ(2U, auxNames.size());
    ASSERT_TRUE(auxNames.contains(100));
    EXPECT_EQ((pldm::platform_mc::AuxiliaryNames{{{"en", "Temp_0"}}}),
              std::get<0>(auxNames.at(100)));
    EXPECT_EQ(chassisPath, std::get<1>(auxNames.at(100)));
    ASSERT_TRUE(auxNames.contains(102));
    EXPECT_EQ((pldm::platform_mc::AuxiliaryNames{{{"en", "Kept"}}}),
              std::get<0>(auxNames.at(102)));

    const auto& ports = terminus.sensorPortInfoOverwriteTbl;
    ASSERT_EQ(1U, ports.size());
    ASSERT_TRUE(ports.contains(101));
    const auto& [type, protocol, maxSpeed, associations] = ports.at(101);
    EXPECT_EQ(pldm::platform_mc::PortType::BidirectionalPort, type);
    ASSERT_EQ(1U, associations.size());
    EXPECT_EQ("associated_port", associations[0].forward);
    EXPECT_EQ("associated_port", associations[0].reverse);
    EXPECT_EQ(chassisPath + "/NetworkAdapters/NIC_0/Ports/Port_0",
              associations[0].path);
}

TEST_F(TerminusInventoryTest, loadDeviceConfigsLinksTheCx9PortsOfItsRecord)
{
    std::string uuid("00000000-0000-0000-0000-000000000239");
    Terminus terminus(0x39, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);

    // The CX_0_PLDM record as entity-manager publishes it on vr-nvl-bmc:
    // vr-bmc-cx9_io.json filled in with the NetworkAdapterName, PortName0
    // and PortName1 of CX_0. The Ports properties are named by sensor ID.
    // EID 61 is the EID of CX_0 on vr-nvl-bmc.
    const std::string chassisPath = chassisOf("CX_0");
    const std::string record = platformPath + std::string("CX_0_PLDM");
    const std::string intf = pldm::em_device::pldmDeviceIntf;
    inventory.addInterface(record, intf,
                           {{"Name", std::string("CX_0_PLDM")},
                            {"NetworkAdapter", std::string("NIC_0")},
                            {"PortMaxSpeedMBps", uint64_t{100000}}});
    inventory.addInterface(
        record, intf + ".SensorAuxNames",
        {{"Port_0", uint64_t{200}}, {"Port_1", uint64_t{201}}});
    inventory.addInterface(
        record, intf + ".Ports",
        {{"200", std::string("C3_1")}, {"201", std::string("C4_2")}});

    stdexec::sync_wait(
        terminus.loadDeviceConfigs(deviceOf("CX_0", 61), chassisPath));

    // The record names the link-state sensors and gives them the ports
    // nsmd creates under the NIC.
    EXPECT_EQ(chassisPath + "/NetworkAdapters/NIC_0",
              terminus.networkAdapterPath);
    const auto& auxNames = terminus.sensorAuxNameOverwriteTbl;
    EXPECT_EQ((pldm::platform_mc::AuxiliaryNames{{{"en", "Port_0"}}}),
              std::get<0>(auxNames.at(200)));
    EXPECT_EQ((pldm::platform_mc::AuxiliaryNames{{{"en", "Port_1"}}}),
              std::get<0>(auxNames.at(201)));
    const auto& ports = terminus.sensorPortInfoOverwriteTbl;
    ASSERT_EQ(2U, ports.size());
    for (const auto& [sensorId, port] :
         std::map<uint16_t, std::string>{{200, "C3_1"}, {201, "C4_2"}})
    {
        SCOPED_TRACE(sensorId);
        ASSERT_TRUE(ports.contains(sensorId));
        const auto& [type, protocol, maxSpeed, associations] =
            ports.at(sensorId);
        EXPECT_EQ(pldm::platform_mc::PortType::BidirectionalPort, type);
        EXPECT_EQ(100000U, maxSpeed);
        ASSERT_EQ(1U, associations.size());
        EXPECT_EQ("associated_port", associations[0].forward);
        EXPECT_EQ("associated_port", associations[0].reverse);
        // The full path, not one built from chassisPath, pins the layout
        // of the port objects nsmd creates.
        EXPECT_EQ(std::string("/xyz/openbmc_project/inventory/system/chassis/"
                              "CX_0/NetworkAdapters/NIC_0/Ports/") +
                      port,
                  associations[0].path);
    }
}

TEST_F(TerminusInventoryTest, loadDeviceConfigsOfADeviceWithoutARecord)
{
    std::string uuid("00000000-0000-0000-0000-000000000234");
    Terminus terminus(0x34, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    const std::string chassisPath = chassisOf("Dev_234");
    inventory.addInterface(chassisPath + "/aux_100", sensorAuxNameIntf,
                           {{"SensorId", uint64_t{100}},
                            {"AuxNames", std::vector<std::string>{"Aux"}}});
    // The network adapter and PlugParent of a record that is gone.
    terminus.networkAdapterPath = chassisPath + "/NetworkAdapters/NIC_0";
    terminus.plugParentPath = chassisOf("OSFP_Board_0");

    // The SensorAuxName configs of the object name the sensors.
    stdexec::sync_wait(
        terminus.loadDeviceConfigs(deviceOf("Dev_234", 0x58), chassisPath));
    EXPECT_TRUE(terminus.networkAdapterPath.empty());
    EXPECT_TRUE(terminus.plugParentPath.empty());
    ASSERT_TRUE(terminus.sensorAuxNameOverwriteTbl.contains(100));
    EXPECT_EQ((pldm::platform_mc::AuxiliaryNames{{{"en", "Aux"}}}),
              std::get<0>(terminus.sensorAuxNameOverwriteTbl.at(100)));
    EXPECT_TRUE(terminus.sensorPortInfoOverwriteTbl.empty());
}

TEST_F(TerminusInventoryTest, deviceInventoryIsItsOwnObjectsAndItsParent)
{
    // EM writes "Dev-23.2" into a path as "Dev_23_2"; the objects of that
    // name are the device's in any category of the system inventory, and
    // so is the object of its ParentChassis, after them.
    std::string uuid("00000000-0000-0000-0000-000000000232");
    Terminus terminus(0x32, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    const pldm::MctpInfo mctpInfo(0x53, uuid, "usb", 1, std::string("Dev-23.2"),
                                  "mctp-over-usb", std::nullopt);
    ASSERT_EQ(terminusManager.mapTid(mctpInfo, terminus.getTid()),
              terminus.getTid());
    addNvDevice(inventory, "Dev-23.2", 0x53, "board/Module_0");

    const std::string component =
        "/xyz/openbmc_project/inventory/system/component/Dev_23_2";
    const std::string module =
        "/xyz/openbmc_project/inventory/system/board/Module_0";
    const std::vector<std::string> paths{
        chassisOf("Dev_23_2"), component, chassisOf("Dev-23.2"), module,
        chassisOf("Dev_23_20")};
    EXPECT_EQ(std::make_pair(std::string("Dev-23.2"),
                             std::vector<std::string>{chassisOf("Dev_23_2"),
                                                      component, module}),
              deviceInventoryOf(terminus, paths));
    EXPECT_EQ("Dev-23.2", terminus.deviceName);
    EXPECT_FALSE(terminus.deviceInventoryWarned);
}

TEST_F(TerminusInventoryTest, deviceInventoryHasTheParentChassisOfItsDevice)
{
    std::string uuid("00000000-0000-0000-0000-000000000237");
    Terminus terminus(0x37, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    const pldm::MctpInfo mctpInfo(0x60, uuid, "usb", 1, std::string("CPU_0"),
                                  "mctp-over-usb", std::nullopt);
    ASSERT_EQ(terminusManager.mapTid(mctpInfo, terminus.getTid()),
              terminus.getTid());
    const std::string systemRoot = pldm::em_device::systemRoot;

    // An HMC CPU: its module is type-prefixed, relative to the system
    // inventory; an object of the same name elsewhere is not it.
    addNvDevice(inventory, "CPU_0", 0x60, "board/HGX_ProcessorModule_0");
    const std::string hmcModule = systemRoot + "board/HGX_ProcessorModule_0";
    std::vector<std::string> paths{hmcModule,
                                   systemRoot + "chassis/HGX_ProcessorModule_0",
                                   systemRoot + "board/HGX_ProcessorModule_1"};
    EXPECT_EQ(std::make_pair(std::string("CPU_0"),
                             std::vector<std::string>{hmcModule}),
              deviceInventoryOf(terminus, paths));

    // A C2 BMC CPU: its module is a plain name, an object of that name in
    // any category.
    addNvDevice(inventory, "CPU_0", 0x60, "ProcessorModule_0");
    const std::string bmcModule = systemRoot + "chassis/ProcessorModule_0";
    paths = {bmcModule, hmcModule};
    EXPECT_EQ(std::make_pair(std::string("CPU_0"),
                             std::vector<std::string>{bmcModule}),
              deviceInventoryOf(terminus, paths));

    // An object named after the device comes first, its module stays.
    const std::string cpu = systemRoot + "processors/CPU_0";
    paths.push_back(cpu);
    EXPECT_EQ(std::make_pair(std::string("CPU_0"),
                             std::vector<std::string>{cpu, bmcModule}),
              deviceInventoryOf(terminus, paths));

    // A ParentChassis that names the device's own object is taken once.
    addNvDevice(inventory, "CPU_0", 0x60, "processors/CPU_0");
    EXPECT_EQ(std::make_pair(std::string("CPU_0"),
                             std::vector<std::string>{cpu}),
              deviceInventoryOf(terminus, paths));
}

TEST_F(TerminusInventoryTest, deviceInventoryOfNoObjectIsLoggedOnce)
{
    std::string uuid("00000000-0000-0000-0000-000000000238");
    Terminus terminus(0x38, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    const std::string module = chassisOf("ProcessorModule_0");

    // A terminus without an endpoint has no device.
    EXPECT_FALSE(terminus.findDeviceInventory({module}));
    EXPECT_TRUE(terminus.deviceInventoryWarned);
    EXPECT_TRUE(terminus.deviceName.empty());

    // Nor has one whose endpoint is no NvDevice.
    const pldm::MctpInfo mctpInfo(0x61, uuid, "usb", 1, std::string("CPU_0"),
                                  "mctp-over-usb", std::nullopt);
    ASSERT_EQ(terminusManager.mapTid(mctpInfo, terminus.getTid()),
              terminus.getTid());
    EXPECT_FALSE(terminus.findDeviceInventory({module}));
    EXPECT_TRUE(terminus.deviceInventoryWarned);

    // A device without an object of its own or of its module binds to
    // nothing, and stays logged until an object binds. The device is known.
    addNvDevice(inventory, "CPU_0", 0x61, "ProcessorModule_1");
    EXPECT_FALSE(terminus.findDeviceInventory({module}));
    EXPECT_EQ("CPU_0", terminus.deviceName);
    EXPECT_TRUE(terminus.deviceInventoryWarned);
    addNvDevice(inventory, "CPU_0", 0x61, "ProcessorModule_0");
    EXPECT_EQ(std::make_pair(std::string("CPU_0"),
                             std::vector<std::string>{module}),
              deviceInventoryOf(terminus, {module}));
    EXPECT_FALSE(terminus.deviceInventoryWarned);

    // Losing the object again is logged again.
    EXPECT_FALSE(terminus.findDeviceInventory({}));
    EXPECT_TRUE(terminus.deviceInventoryWarned);
}

TEST_F(TerminusInventoryTest, deviceInventoryOfTheEndpointByNameOrEid)
{
    std::string uuid("00000000-0000-0000-0000-000000000232");
    Terminus terminus(0x32, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    const std::string chassisPath = chassisOf("Dev_232");
    addNvDevice(inventory, "Dev_232", 0x54);
    addPldmRecord(inventory, "Dev_232");

    // The endpoint is the device's when it has the device's EID or the
    // device's name. Its name is that of its MCTP target record, which may
    // differ from the device's (BF4_0). A device on two media has an
    // endpoint per medium under its name; the terminus moved to the one
    // with another EID (0x55) still gets the device.
    // SensorAuxName configs of the object are picked by the device's EID,
    // also for the endpoint of another medium.
    inventory.addInterface(chassisPath + "/aux_102", sensorAuxNameIntf,
                           {{"SensorId", uint64_t{102}},
                            {"AuxNames", std::vector<std::string>{"Dev"}},
                            {"EID", uint64_t{0x54}}});
    inventory.addInterface(chassisPath + "/aux_103", sensorAuxNameIntf,
                           {{"SensorId", uint64_t{103}},
                            {"AuxNames", std::vector<std::string>{"Other"}},
                            {"EID", uint64_t{0x55}}});
    struct Case
    {
        std::optional<std::string> name;
        uint8_t eid;
        bool found;
    };
    const std::vector<Case> cases{
        {std::nullopt, 0x54, true}, {"", 0x54, true},
        {"Dev_232", 0x54, true},    {"BF4_0", 0x54, true},
        {"Dev_232", 0x55, true},    {"BF4_0", 0x55, false},
        {"", 0x55, false},          {std::nullopt, 0x55, false}};
    for (const auto& [name, eid, found] : cases)
    {
        SCOPED_TRACE(
            name.value_or("<no name>") + " EID " + std::to_string(eid));
        terminusManager.unmapTid(terminus.getTid());
        const pldm::MctpInfo mctpInfo(eid, uuid, "usb", 1, name,
                                      "mctp-over-usb", std::nullopt);
        ASSERT_EQ(terminusManager.mapTid(mctpInfo, terminus.getTid()),
                  terminus.getTid());
        terminus.sensorAuxNameOverwriteTbl.clear();

        std::optional<Terminus::DeviceInventory> device =
            terminus.findDeviceInventory({chassisPath});
        ASSERT_EQ(found, device.has_value());
        if (!found)
        {
            continue;
        }
        EXPECT_EQ(std::vector<std::string>{chassisPath}, device->paths);
        stdexec::sync_wait(
            terminus.loadDeviceConfigs(device->device, chassisPath));
        EXPECT_TRUE(terminus.sensorAuxNameOverwriteTbl.contains(100));
        EXPECT_TRUE(terminus.sensorAuxNameOverwriteTbl.contains(102));
        EXPECT_FALSE(terminus.sensorAuxNameOverwriteTbl.contains(103));
    }
}

TEST_F(TerminusInventoryTest, deviceInventoryOfADeviceWithoutAValidEid)
{
    std::string uuid("00000000-0000-0000-0000-000000000235");
    Terminus terminus(0x35, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    const pldm::MctpInfo mctpInfo(0x5A, uuid, "usb", 1, std::string("Dev_235"),
                                  "mctp-over-usb", std::nullopt);
    ASSERT_EQ(terminusManager.mapTid(mctpInfo, terminus.getTid()),
              terminus.getTid());
    const std::string chassisPath = chassisOf("Dev_235");
    addPldmRecord(inventory, "Dev_235");
    inventory.addInterface(chassisPath + "/aux_102", sensorAuxNameIntf,
                           {{"SensorId", uint64_t{102}},
                            {"AuxNames", std::vector<std::string>{"Dev"}},
                            {"EID", uint64_t{0x5A}}});
    inventory.addInterface(chassisPath + "/aux_103", sensorAuxNameIntf,
                           {{"SensorId", uint64_t{103}},
                            {"AuxNames", std::vector<std::string>{"Other"}},
                            {"EID", uint64_t{0x5B}}});

    // A device without an EID, or with an invalid one, is still the
    // endpoint's by its name: it binds, and its SensorAuxName configs are
    // picked by the endpoint's EID.
    const std::vector<std::optional<pldm::utils::PropertyValue>> eids{
        std::nullopt, uint64_t{0xFF}, std::string("x")};
    for (const auto& eid : eids)
    {
        SCOPED_TRACE(
            eid ? "EID of variant index " + std::to_string(eid->index())
                : std::string("no EID"));
        pldm::utils::PropertyMap props{{"Name", std::string("Dev_235")},
                                       {"Kind", std::string("gpu")}};
        if (eid)
        {
            props.emplace("EID", *eid);
        }
        inventory.addInterface(platformPath + std::string("Dev_235"),
                               pldm::em_device::nvDeviceIntf, props);
        terminus.sensorAuxNameOverwriteTbl.clear();

        std::optional<Terminus::DeviceInventory> device =
            terminus.findDeviceInventory({chassisPath});
        ASSERT_TRUE(device.has_value());
        EXPECT_FALSE(device->device.eid.has_value());
        EXPECT_EQ(std::vector<std::string>{chassisPath}, device->paths);
        stdexec::sync_wait(
            terminus.loadDeviceConfigs(device->device, chassisPath));
        EXPECT_TRUE(terminus.sensorAuxNameOverwriteTbl.contains(100));
        EXPECT_TRUE(terminus.sensorAuxNameOverwriteTbl.contains(102));
        EXPECT_FALSE(terminus.sensorAuxNameOverwriteTbl.contains(103));
    }
}

/** @brief Publish @p roles as the SensorRoles of the PLDMDevice record of
 *         the device @p name. */
void addSensorRoles(pldm::utils::FakeInventory& inventory,
                    const std::string& name,
                    const pldm::utils::PropertyMap& roles)
{
    inventory.addInterface(
        platformPath + name + "_PLDM",
        std::string(pldm::em_device::pldmDeviceIntf) + ".SensorRoles", roles);
}

/** Terminus 0x3A, the endpoint (EID 0x62, name Dev_23A) of the device
 *  Dev_23A, whose PLDMDevice record may carry SensorRoles. */
class DeviceRecordSensorRolesTest : public TerminusInventoryTest
{
  protected:
    using Roles = std::map<std::string, std::string>;

    void SetUp() override
    {
        TerminusInventoryTest::SetUp();
        mapEndpoint("Dev_23A");
    }

    /** Map the terminus to EID 0x62 under the endpoint name @p name. */
    void mapEndpoint(std::optional<std::string> name)
    {
        terminusManager.unmapTid(terminus.getTid());
        const pldm::MctpInfo mctpInfo(0x62, uuid, "usb", 1, std::move(name),
                                      "mctp-over-usb", std::nullopt);
        ASSERT_EQ(terminusManager.mapTid(mctpInfo, terminus.getTid()),
                  terminus.getTid());
    }

    /** Publish Dev_23A with @p eid and its record, with @p roles as its
     *  SensorRoles when given. */
    void publishDevice(std::optional<pldm::utils::PropertyMap> roles,
                       std::optional<uint64_t> eid = 0x62)
    {
        inventory.clear();
        addNvDevice(inventory, "Dev_23A", eid);
        addPldmRecord(inventory, "Dev_23A");
        if (roles)
        {
            addSensorRoles(inventory, "Dev_23A", *roles);
        }
    }

    std::string uuid{"00000000-0000-0000-0000-00000000023A"};
    Terminus terminus{0x3A, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager};
    const pldm::utils::PropertyMap tempRole{
        {"primary_temperature_sensor",
         std::string("ProcessorModule_0_CPU_0_TempLimit_0")}};
    const Roles tempRoles{{pldm::em_device::primaryTemperatureSensor,
                           "ProcessorModule_0_CPU_0_TempLimit_0"}};
};

TEST_F(DeviceRecordSensorRolesTest, scanLoadsThemWithoutAChassisOfTheDevice)
{
    // As a CPU on VR-NVL: the device's object is component/<Name>, an
    // Item.Chassis the scan does not offer, so it binds no object.
    publishDevice(tempRole);
    inventory.addInterface(
        pldm::em_device::componentRoot + std::string("Dev_23A"),
        "xyz.openbmc_project.Inventory.Item.Chassis", {});
    auto rc = stdexec::sync_wait(terminus.scanInventories());
    ASSERT_TRUE(rc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*rc));
    EXPECT_EQ("Dev_23A", terminus.deviceName);
    EXPECT_TRUE(terminus.deviceInventoryWarned);
    EXPECT_EQ(tempRoles, terminus.sensorRoles);
}

TEST_F(DeviceRecordSensorRolesTest, deviceOfTheEndpointByNameBeforeEid)
{
    // Another device whose record names its own temperature sensor.
    auto publishOther =
        [this](const std::string& name, std::optional<uint64_t> eid) {
            addNvDevice(inventory, name, eid);
            addPldmRecord(inventory, name);
            addSensorRoles(inventory, name,
                           {{"primary_temperature_sensor",
                             std::string(name + "_TempLimit_0")}});
        };
    const Roles otherRoles{
        {pldm::em_device::primaryTemperatureSensor, "Dev_23B_TempLimit_0"}};

    // Dev_23A has the endpoint's name, Dev_23B its EID: Dev_23A, whatever
    // its EID.
    for (const auto eid :
         {std::optional<uint64_t>(0x62), std::optional<uint64_t>(0x70),
          std::optional<uint64_t>()})
    {
        SCOPED_TRACE(eid ? std::to_string(*eid) : "no EID");
        publishDevice(tempRole, eid);
        publishOther("Dev_23B", 0x62);
        terminus.loadSensorRoles();
        EXPECT_EQ(tempRoles, terminus.sensorRoles);
    }

    // No device has the endpoint's name (one named after its MCTP target
    // record), or the endpoint has none: Dev_23B, by EID.
    for (const auto& name :
         {std::optional<std::string>("BF4_0"), std::optional<std::string>()})
    {
        SCOPED_TRACE(name.value_or("no name"));
        ASSERT_NO_FATAL_FAILURE(mapEndpoint(name));
        terminus.loadSensorRoles();
        EXPECT_EQ(otherRoles, terminus.sensorRoles);
    }

    // Two devices with the endpoint's EID: neither.
    publishOther("Dev_23C", 0x62);
    for (const auto& name :
         {std::optional<std::string>("BF4_0"), std::optional<std::string>()})
    {
        SCOPED_TRACE(name.value_or("no name"));
        ASSERT_NO_FATAL_FAILURE(mapEndpoint(name));
        terminus.sensorRoles = otherRoles;
        terminus.loadSensorRoles();
        EXPECT_TRUE(terminus.sensorRoles.empty());
    }
}

TEST_F(DeviceRecordSensorRolesTest, eachLoadReplacesThem)
{
    publishDevice(tempRole);
    terminus.loadSensorRoles();
    ASSERT_EQ(tempRoles, terminus.sensorRoles);

    // Other roles.
    const std::string control = "ProcessorModule_0_CPU_0_TDPPowerNonvolatile_0";
    publishDevice(pldm::utils::PropertyMap{{"primary_power_control", control}});
    terminus.loadSensorRoles();
    EXPECT_EQ((Roles{{pldm::em_device::primaryPowerControl, control}}),
              terminus.sensorRoles);

    // A record without SensorRoles, and a device without a record.
    publishDevice(std::nullopt);
    terminus.loadSensorRoles();
    EXPECT_TRUE(terminus.sensorRoles.empty());
    inventory.clear();
    addNvDevice(inventory, "Dev_23A", 0x62);
    terminus.loadSensorRoles();
    EXPECT_TRUE(terminus.sensorRoles.empty());

    // No device of the endpoint (Dev_23A has neither its name nor its
    // EID now), and no endpoint.
    publishDevice(tempRole, 0x70);
    terminus.loadSensorRoles();
    ASSERT_EQ(tempRoles, terminus.sensorRoles);
    ASSERT_NO_FATAL_FAILURE(mapEndpoint(std::string("Dev_999")));
    terminus.loadSensorRoles();
    EXPECT_TRUE(terminus.sensorRoles.empty());
    ASSERT_NO_FATAL_FAILURE(mapEndpoint(std::string("Dev_23A")));
    terminus.loadSensorRoles();
    ASSERT_EQ(tempRoles, terminus.sensorRoles);
    terminusManager.unmapTid(terminus.getTid());
    terminus.loadSensorRoles();
    EXPECT_TRUE(terminus.sensorRoles.empty());
}

TEST_F(DeviceRecordSensorRolesTest, deviceConfigsLeaveThemAlone)
{
    // The inventory of the device loads the names of its record, not its
    // roles, whether it is found first, again, or no more.
    publishDevice(tempRole);
    const Roles sentinel{{"sentinel", "x"}};
    terminus.sensorRoles = sentinel;
    const std::vector<std::string> paths{chassisOf("Dev_23A")};
    auto load = [this, &paths]() {
        std::optional<Terminus::DeviceInventory> found =
            terminus.findDeviceInventory(paths);
        if (found)
        {
            stdexec::sync_wait(terminus.loadDeviceConfigs(
                found->device, found->paths.front()));
        }
        return found.has_value();
    };
    EXPECT_TRUE(load());
    EXPECT_TRUE(terminus.sensorAuxNameOverwriteTbl.contains(100));
    EXPECT_EQ(sentinel, terminus.sensorRoles);

    ASSERT_EQ("Dev_23A", terminus.deviceName);
    EXPECT_TRUE(load());
    EXPECT_EQ(sentinel, terminus.sensorRoles);

    // Neither the EID nor the name of the endpoint is the device's now.
    addNvDevice(inventory, "Dev_23A", 0x63);
    ASSERT_NO_FATAL_FAILURE(mapEndpoint(std::string("Dev_999")));
    EXPECT_FALSE(load());
    EXPECT_TRUE(terminus.deviceName.empty());
    EXPECT_EQ(sentinel, terminus.sensorRoles);
}

/** @brief An InterfacesAdded signal of @p intf with @p props at @p path,
 *         ready to be read. */
sdbusplus::message_t interfacesAdded(
    sdbusplus::bus_t& bus, const std::string& path, const std::string& intf,
    const pldm::dbus::PropertyMap& props)
{
    auto msg = bus.new_signal(
        path.c_str(), "org.freedesktop.DBus.ObjectManager", "InterfacesAdded");
    msg.append(sdbusplus::object_path(path),
               pldm::dbus::InterfaceMap{{intf, props}});
    EXPECT_GE(sd_bus_message_seal(msg.get(), 0, 0), 0);
    EXPECT_GE(sd_bus_message_rewind(msg.get(), true), 0);
    return msg;
}

TEST_F(TerminusInventoryTest, interfaceAddedOfItsNvDeviceConfiguresTheTerminus)
{
    std::string uuid("00000000-0000-0000-0000-000000000233");
    const pldm::tid_t tid = 0x33;
    auto terminus = std::make_shared<Terminus>(
        tid, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid, terminusManager);
    termini[tid] = terminus;
    const pldm::MctpInfo mctpInfo(0x56, uuid, "usb", 1, std::string("Dev_233"),
                                  "mctp-over-usb", std::nullopt);
    ASSERT_EQ(terminusManager.mapTid(mctpInfo, tid), tid);
    auto bus = sdbusplus::bus::new_default();

    // The terminus is being initialized when the records of its device
    // arrive. A record of another device does not concern it.
    const std::string nvDevice = platformPath + std::string("Dev_233");
    inventory.addInterface(nvDevice, pldm::em_device::nvDeviceIntf,
                           {{"Name", std::string("Dev_233")},
                            {"Kind", std::string("cpu")},
                            {"EID", uint64_t{0x56}},
                            {"Instance", uint64_t{3}},
                            {"ParentChassis", std::string("CPUModule_3")}});
    auto msg = interfacesAdded(
        bus, platformPath + std::string("Dev_999"),
        pldm::em_device::nvDeviceIntf,
        {{"Name", std::string("Dev_999")}, {"EID", uint64_t{0x57}}});
    terminus->interfaceAdded(msg);
    EXPECT_FALSE(terminus->getTerminusName().has_value());
    EXPECT_FALSE(terminus->needRefresh);

    // Its NvDevice: the config it yields applies.
    msg = interfacesAdded(
        bus, nvDevice, pldm::em_device::nvDeviceIntf,
        {{"Name", std::string("Dev_233")}, {"EID", uint64_t{0x56}}});
    terminus->interfaceAdded(msg);
    EXPECT_EQ("CPUModule_3", terminus->getTerminusName().value_or(""));
    EXPECT_EQ(std::optional<uint16_t>(3), terminus->getInstance());
    EXPECT_EQ(std::optional<uint16_t>(0), terminus->getCpuIndex());
    EXPECT_TRUE(terminus->needRefresh);

    // Its PLDM device record, named after the device, concerns the terminus
    // but gives no terminus config and does not reload it: the terminus
    // keeps its config, even though its NvDevice has changed meanwhile.
    const pldm::utils::PropertyMap movedDevice{
        {"Name", std::string("Dev_233")},
        {"Kind", std::string("cpu")},
        {"EID", uint64_t{0x56}},
        {"Instance", uint64_t{4}},
        {"ParentChassis", std::string("CPUModule_4")}};
    inventory.addInterface(nvDevice, pldm::em_device::nvDeviceIntf,
                           movedDevice);
    terminus->needRefresh = false;
    const std::string record = nvDevice + "_PLDM";
    inventory.addInterface(record, pldm::em_device::pldmDeviceIntf,
                           {{"Name", std::string("Dev_233_PLDM")},
                            {"MCTPTargetName", std::string("Dev_233")},
                            {"TerminusName", std::string("Late_0")},
                            {"TerminusInstance", uint64_t{2}},
                            {"CpuIndex", uint64_t{1}}});
    msg = interfacesAdded(bus, record, pldm::em_device::pldmDeviceIntf,
                          {{"Name", std::string("Dev_233_PLDM")}});
    terminus->interfaceAdded(msg);
    EXPECT_TRUE(terminus->needRefresh);
    EXPECT_EQ("CPUModule_3", terminus->getTerminusName().value_or(""));
    EXPECT_EQ(std::optional<uint16_t>(3), terminus->getInstance());
    EXPECT_EQ(std::optional<uint16_t>(0), terminus->getCpuIndex());

    // The NvDevice signal does reload it.
    msg = interfacesAdded(
        bus, nvDevice, pldm::em_device::nvDeviceIntf,
        {{"Name", std::string("Dev_233")}, {"EID", uint64_t{0x56}}});
    terminus->interfaceAdded(msg);
    EXPECT_EQ("CPUModule_4", terminus->getTerminusName().value_or(""));
    EXPECT_EQ(std::optional<uint16_t>(4), terminus->getInstance());
}

TEST_F(TerminusInventoryTest, interfaceAddedMatchesARecordOfTheScannedDevice)
{
    std::string uuid("00000000-0000-0000-0000-000000000236");
    const pldm::tid_t tid = 0x36;
    auto terminus = std::make_shared<Terminus>(
        tid, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid, terminusManager);
    termini[tid] = terminus;
    // The endpoint is named after its MCTP target record, not the device.
    pldm::MctpInfo mctpInfo(0x5C, uuid, "usb", 1, std::string("BF4_0"),
                            "mctp-over-usb", std::nullopt);
    ASSERT_EQ(terminusManager.mapTid(mctpInfo, tid), tid);
    auto bus = sdbusplus::bus::new_default();
    addNvDevice(inventory, "BlueField_0", 0x5C);
    addNvDevice(inventory, "BlueField_1", 0x5D);
    addNvDevice(inventory, "BlueField_2", std::nullopt);

    auto interestedIn = [&](const pldm::dbus::PropertyMap& props) {
        terminus->needRefresh = false;
        auto msg = interfacesAdded(bus, platformPath + std::string("Record"),
                                   pldm::em_device::pldmDeviceIntf, props);
        terminus->interfaceAdded(msg);
        return terminus->needRefresh;
    };
    // A scan finds the device of the endpoint, whether or not it has an
    // inventory object.
    auto scan = [&]() {
        terminus->findDeviceInventory({});
        return !terminus->deviceName.empty();
    };
    const pldm::dbus::PropertyMap byName{
        {"Name", std::string("BlueField_0_PLDM")}};
    const pldm::dbus::PropertyMap byTarget{
        {"Name", std::string("Record_PLDM")},
        {"MCTPTargetName", std::string("BlueField_0")}};
    const pldm::dbus::PropertyMap otherDevice{
        {"Name", std::string("BlueField_1_PLDM")}};

    // Before a scan, the device of the endpoint is not known: its record
    // names neither the endpoint nor a known device.
    EXPECT_FALSE(interestedIn(byName));
    EXPECT_FALSE(interestedIn(byTarget));

    // The scan finds BlueField_0 by EID: its record is matched by Name or
    // MCTPTargetName from then on. A Name without the suffix, or with an
    // empty device name before it, names no device.
    ASSERT_TRUE(scan());
    EXPECT_EQ("BlueField_0", terminus->deviceName);
    EXPECT_TRUE(interestedIn(byName));
    EXPECT_TRUE(interestedIn(byTarget));
    EXPECT_FALSE(interestedIn(otherDevice));
    EXPECT_FALSE(interestedIn({{"Name", std::string("BlueField_0")}}));
    EXPECT_FALSE(interestedIn({{"Name", std::string("_PLDM")}}));

    // So for an endpoint without a name.
    terminusManager.unmapTid(tid);
    std::get<4>(mctpInfo) = std::nullopt;
    ASSERT_EQ(terminusManager.mapTid(mctpInfo, tid), tid);
    EXPECT_TRUE(interestedIn(byName));
    EXPECT_TRUE(interestedIn(byTarget));
    EXPECT_FALSE(interestedIn(otherDevice));

    // A rescan that no longer finds the device forgets it: one that finds
    // no valid EID, and one that finds another EID.
    addNvDevice(inventory, "BlueField_0", std::nullopt);
    ASSERT_FALSE(scan());
    EXPECT_FALSE(interestedIn(byName));
    addNvDevice(inventory, "BlueField_0", 0x5C);
    ASSERT_TRUE(scan());
    ASSERT_TRUE(interestedIn(byName));
    addNvDevice(inventory, "BlueField_0", 0x5E);
    ASSERT_FALSE(scan());
    EXPECT_FALSE(interestedIn(byName));
    EXPECT_FALSE(interestedIn(byTarget));
}

TEST_F(TerminusInventoryTest,
       getInfoForNVSwitchFromEMEarlyReturnAndMalformedAssociationCoverage)
{
    std::string uuid("00000000-0000-0000-0000-000000000219");
    Terminus terminus(0x2A, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    const std::string rootPath =
        "/xyz/openbmc_project/inventory/system/chassis/cov219";
    const std::string switchInterface =
        "xyz.openbmc_project.Configuration.NSM_NVSwitch.Switch";
    const std::string nvlink =
        "xyz.openbmc_project.Inventory.Item.Switch.SwitchType.NVLink";
    const std::string validRootPath = rootPath + "_valid";
    inventory.addInterface(
        validRootPath + "/switch", switchInterface,
        {{"Name", std::string("switch219_valid")},
         {"SwitchType", nvlink},
         {"SwitchSupportedProtocols", std::vector<std::string>{nvlink}},
         {"Association",
          std::vector<std::string>{"chassis", "all_switches", rootPath}}});

    std::string switchType =
        "xyz.openbmc_project.Inventory.Item.Switch.SwitchType.Ethernet";
    std::vector<std::string> switchProtocols{};
    std::vector<pldm::dbus::PathAssociation> associations{};
    terminus.switchBandwidthSensor =
        std::make_shared<oem_nvidia::SwitchBandwidthSensor>(
            static_cast<pldm::tid_t>(0x2A), "preexisting", switchType,
            switchProtocols, associations);
    auto existingSensor = terminus.switchBandwidthSensor;

    // An existing sensor is kept even though a valid configuration exists.
    auto earlyRc =
        stdexec::sync_wait(terminus.getInfoForNVSwitchFromEM(validRootPath));
    ASSERT_TRUE(earlyRc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*earlyRc));
    EXPECT_EQ(existingSensor, terminus.switchBandwidthSensor);

    // Without one, the valid configuration creates it.
    terminus.switchBandwidthSensor.reset();
    auto validRc =
        stdexec::sync_wait(terminus.getInfoForNVSwitchFromEM(validRootPath));
    ASSERT_TRUE(validRc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*validRc));
    ASSERT_NE(nullptr, terminus.switchBandwidthSensor);
    EXPECT_EQ("switch219_valid",
              terminus.switchBandwidthSensor->getSensorName());

    terminus.switchBandwidthSensor.reset();
    inventory.addInterface(
        rootPath + "/switch_bad", switchInterface,
        {{"Name", std::string("switch219")},
         {"SwitchType",
          std::string(
              "xyz.openbmc_project.Inventory.Item.Switch.SwitchType.Ethernet")},
         {"SwitchSupportedProtocols", std::vector<std::string>{"PCIe"}},
         {"Association", std::vector<std::string>{"bad", "assoc"}}});

    auto malformedRc =
        stdexec::sync_wait(terminus.getInfoForNVSwitchFromEM(rootPath));
    ASSERT_TRUE(malformedRc.has_value());
    EXPECT_EQ(PLDM_FAILED, std::get<0>(*malformedRc));
    EXPECT_EQ(nullptr, terminus.switchBandwidthSensor);
}

TEST_F(TerminusInventoryTest, getInventoryParentStoresFirstEndpointCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000021B");
    Terminus terminus(0x2C, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    const std::string rootPath =
        "/xyz/openbmc_project/inventory/system/chassis/cov21B";

    // Owned by neither the mapper nor Entity Manager, so the endpoints are
    // found only through the owner that the mapper reports.
    inventory.addInterface(
        rootPath + "/parent_chassis", "xyz.openbmc_project.Association",
        {{"endpoints",
          std::vector<std::string>{
              "/xyz/openbmc_project/inventory/system/chassis/parent0",
              "/xyz/openbmc_project/inventory/system/chassis/parent1"}}},
        "xyz.openbmc_project.Inventory.Manager");

    InventoryManager::ParentMap parents;
    auto rc = stdexec::sync_wait(
        InventoryManager::getInventoryParent(rootPath, parents));
    ASSERT_TRUE(rc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*rc));
    ASSERT_TRUE(parents.contains(rootPath));
    EXPECT_EQ("/xyz/openbmc_project/inventory/system/chassis/parent0",
              parents.at(rootPath));
}

TEST_F(TerminusInventoryTest, getInventoryParentIgnoresEmptyEndpointsCoverage)
{
    std::string uuid("00000000-0000-0000-0000-00000000021C");
    Terminus terminus(0x2D, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    const std::string rootPath =
        "/xyz/openbmc_project/inventory/system/chassis/cov21C";

    inventory.addInterface(rootPath + "/parent_chassis",
                           "xyz.openbmc_project.Association",
                           {{"endpoints", std::vector<std::string>{}}},
                           "xyz.openbmc_project.Inventory.Manager");

    InventoryManager::ParentMap parents;
    auto rc = stdexec::sync_wait(
        InventoryManager::getInventoryParent(rootPath, parents));
    ASSERT_TRUE(rc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*rc));
    EXPECT_FALSE(parents.contains(rootPath));
}

constexpr auto chassis0Path =
    "/xyz/openbmc_project/inventory/system/chassis/Chassis_0";

/** Entity Association PDR: the Network Controller (100, 1) contains Ethernet
 *  port 1 of container 1000, as a CX9 reports it. */
std::vector<uint8_t> networkControllerPdr()
{
    std::vector<uint8_t> pdr(
        sizeof(pldm_pdr_hdr) + sizeof(pldm_pdr_entity_association), 0);
    auto* hdr = reinterpret_cast<pldm_pdr_hdr*>(pdr.data());
    hdr->type = PLDM_PDR_ENTITY_ASSOCIATION;
    auto* body = reinterpret_cast<pldm_pdr_entity_association*>(
        pdr.data() + sizeof(pldm_pdr_hdr));
    body->container_id = htole16(1000);
    body->association_type = PLDM_ENTITY_ASSOCIAION_PHYSICAL;
    body->container.entity_type = htole16(PLDM_ENTITY_NETWORK_CONTROLLER);
    body->container.entity_instance_num = htole16(1);
    body->container.entity_container_id = htole16(100);
    body->num_children = 1;
    body->children[0].entity_type = htole16(PLDM_ENTITY_ETHERNET);
    body->children[0].entity_instance_num = htole16(1);
    body->children[0].entity_container_id = htole16(1000);
    return pdr;
}

/** Termini bound through the shared InventoryManager, which the fixture
 *  resets. addTerminus() creates termini that share the system inventory:
 *  each defines container 1000 and has a state sensor on container 1011,
 *  which no PDR defines, so the sensor associates with the system
 *  inventory. */
class SharedSystemPathTest : public TerminusInventoryTest
{
  protected:
    SharedSystemPathTest()
    {
        InventoryManager::get().reset();
    }

    ~SharedSystemPathTest() override
    {
        termini.clear();
        InventoryManager::get().reset();
    }

    std::shared_ptr<Terminus> addTerminus(pldm::tid_t tid)
    {
        std::string uuid("00000000-0000-0000-0000-000000000300");
        auto terminus = std::make_shared<Terminus>(
            tid, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid, terminusManager);
        termini[tid] = terminus;
        terminus->parseEntityAssociationPDR(networkControllerPdr());
        // Created on the system inventory, as addStateSensor() does.
        std::string associationPath = systemInventoryPath();
        StateSetInfo info{
            EntityInfo{1011, PLDM_ENTITY_ETHERNET, 1},
            {StateSetData{PLDM_STATESET_ID_HEALTHSTATE,
                          PossibleStates{PLDM_STATESET_HEALTH_STATE_NORMAL}}}};
        terminus->stateSensors.emplace_back(std::make_shared<StateSensor>(
            tid, false, 0x200, info, nullptr, associationPath, nullptr));
        terminus->initialized = true;
        return terminus;
    }

    static std::string& systemInventoryPath()
    {
        return InventoryManager::get().systemInventoryPath;
    }

    /** The associations of the terminus's state sensor. */
    static Associations associations(const Terminus& terminus)
    {
        const std::shared_ptr<StateSet>& stateSet =
            terminus.stateSensors.front()->stateSets.front();
        return stateSet->associationDefinitionsIntf->associations();
    }

    /** The inventory the terminus's state sensor associates with. */
    static std::string endpoint(const Terminus& terminus)
    {
        const Associations assocs = associations(terminus);
        return assocs.size() == 1 ? std::get<2>(assocs.front()) : std::string{};
    }

    /** The platform topology names Chassis_0 its top chassis. */
    void publishChassis0()
    {
        inventory.addInterface(
            platformPath + std::string("Topology/TopChassis"),
            pldm::em_device::topChassisIntf,
            {{"Name", std::string("TopChassis")},
             {"Chassis", std::string("Chassis_0")}});
    }

    static int scan(Terminus& terminus)
    {
        auto rc = stdexec::sync_wait(terminus.scanInventories());
        return rc ? std::get<0>(*rc) : PLDM_ERROR;
    }

    static int update(Terminus& terminus)
    {
        auto rc = stdexec::sync_wait(terminus.updateAssociations());
        return rc ? std::get<0>(*rc) : PLDM_ERROR;
    }

    /** A terminus @p tid with SYS_BUS state sensor 0x220 in container
     *  @p busContainer, created on the system inventory as
     *  addStateSensor() does. */
    std::shared_ptr<Terminus> addSysBusTerminus(pldm::tid_t tid,
                                                uint16_t busContainer)
    {
        std::string uuid("00000000-0000-0000-0000-000000000303");
        auto terminus = std::make_shared<Terminus>(
            tid, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid, terminusManager);
        termini[tid] = terminus;
        StateSetInfo info{
            EntityInfo{busContainer, PLDM_ENTITY_SYS_BUS, 1},
            {StateSetData{PLDM_STATESET_ID_HEALTHSTATE,
                          PossibleStates{PLDM_STATESET_HEALTH_STATE_NORMAL}}}};
        std::string associationPath = systemInventoryPath();
        terminus->stateSensors.emplace_back(std::make_shared<StateSensor>(
            tid, false, 0x220, info, nullptr, associationPath, nullptr));
        return terminus;
    }

    /** Make @p terminus the endpoint (EID @p eid) of the NvDevice @p name,
     *  so that a scan binds it to the inventory object of that name. */
    void makeDevice(Terminus& terminus, const std::string& name, uint8_t eid)
    {
        const pldm::MctpInfo mctpInfo(
            eid, "00000000-0000-0000-0000-0000000003FF", "usb", 1, name,
            "mctp-over-usb", std::nullopt);
        ASSERT_EQ(terminusManager.mapTid(mctpInfo, terminus.getTid()),
                  terminus.getTid());
        addNvDevice(inventory, name, eid);
    }

    static constexpr auto modulePath =
        "/xyz/openbmc_project/inventory/system/chassis/ProcessorModule_0";
    static constexpr auto moduleCpuPath =
        "/xyz/openbmc_project/inventory/system/processors/CPU_0";
};

TEST_F(SharedSystemPathTest, systemPathFoundByAnotherTerminusRebindsSensors)
{
    auto a = addTerminus(0x31);
    auto b = addTerminus(0x32);

    // A binds before any scan has found the system, as the first terminus
    // to initialise can: its sensor stays unassociated.
    EXPECT_EQ(PLDM_SUCCESS, update(*a));
    EXPECT_TRUE(associations(*a).empty());

    // B's scan then finds Chassis_0.
    publishChassis0();
    size_t scans = 0;
    dbusAsyncMock::getSubTree = [&scans](const std::string& path, int,
                                         const pldm::dbus::Interfaces& ifaces) {
        if (ifaces == InventoryManager::interestingInterfaces())
        {
            ++scans;
        }
        return pldm::utils::fakeInventory().getSubTree(path, ifaces);
    };
    EXPECT_EQ(PLDM_SUCCESS, scan(*b));
    EXPECT_EQ(chassis0Path, systemInventoryPath());

    // A follows, with no scan or PDR parsing of its own.
    EXPECT_EQ(chassis0Path, endpoint(*a));
    EXPECT_EQ(1U, scans);
}

TEST_F(SharedSystemPathTest, systemPathChangeDefersBusyTermini)
{
    auto initialising = addTerminus(0x33);
    initialising->initialized = false;
    auto refreshing = addTerminus(0x37);
    refreshing->refreshAssociationsTaskHandle.emplace();
    auto scanning = addTerminus(0x34);

    // Neither is re-bound now: each re-runs its refresh once done.
    publishChassis0();
    EXPECT_EQ(PLDM_SUCCESS, scan(*scanning));
    for (const auto& busy : {initialising, refreshing})
    {
        EXPECT_TRUE(busy->needRefresh);
        EXPECT_TRUE(associations(*busy).empty());
    }

    // Finding the same system again changes nothing for the others.
    initialising->needRefresh = false;
    EXPECT_EQ(PLDM_SUCCESS, scan(*scanning));
    EXPECT_FALSE(initialising->needRefresh);
}

TEST_F(SharedSystemPathTest, failedScanKeepsTheSystemPath)
{
    auto terminus = addTerminus(0x35);
    publishChassis0();
    // The InstanceNumber of the CPU of the terminus cannot be read.
    ASSERT_NO_FATAL_FAILURE(makeDevice(*terminus, "CPU_0", 0x35));
    const std::string cpuPath =
        "/xyz/openbmc_project/inventory/system/processors/CPU_0";
    inventory.addInterface(cpuPath, "xyz.openbmc_project.Inventory.Item.Cpu",
                           {});
    inventory.addInterface(cpuPath, oem_nvidia::instanceInterface,
                           {{oem_nvidia::instanceProperty, uint64_t{0}}});
    dbusAsyncMock::getProperty =
        [](const std::string& path, const std::string& property,
           const std::string& interface,
           const std::string& service) -> pldm::utils::PropertyValue {
        if (property == oem_nvidia::instanceProperty)
        {
            throw std::runtime_error("fake Get");
        }
        return pldm::utils::fakeInventory().getProperty(service, path,
                                                        interface, property);
    };

    // The scan throws after it has found Chassis_0, and keeps it.
    EXPECT_EQ(PLDM_FAILED, scan(*terminus));
    EXPECT_EQ(chassis0Path, systemInventoryPath());

    // A scan that throws before it finds anything keeps it too.
    dbusAsyncMock::getSubTree =
        [](const std::string&, int,
           const pldm::dbus::Interfaces&) -> pldm::utils::GetSubTreeResponse {
        throw std::runtime_error("fake GetSubTree");
    };
    EXPECT_EQ(PLDM_FAILED, scan(*terminus));
    EXPECT_EQ(chassis0Path, systemInventoryPath());
}

TEST_F(SharedSystemPathTest, scanWithoutASystemKeepsTheSystemPath)
{
    auto terminus = addTerminus(0x36);
    publishChassis0();
    EXPECT_EQ(PLDM_SUCCESS, scan(*terminus));
    EXPECT_EQ(chassis0Path, systemInventoryPath());

    // Without the record, as when GetSubTree fails, the path is kept.
    inventory.clear();
    EXPECT_EQ(PLDM_SUCCESS, scan(*terminus));
    EXPECT_EQ(chassis0Path, systemInventoryPath());
}

TEST_F(SharedSystemPathTest, scanWithoutATopChassisLeavesNoSystem)
{
    std::shared_ptr<Terminus> terminus = addTerminus(0x3B);
    // Created before any system was found: no association.
    EXPECT_TRUE(associations(*terminus).empty());

    // An overall system that is a chassis, but no TopChassis record.
    inventory.addInterface(chassis0Path, oem_nvidia::overallSystemInterface,
                           {});
    inventory.addInterface(chassis0Path,
                           "xyz.openbmc_project.Inventory.Item.Chassis", {});

    EXPECT_EQ(PLDM_SUCCESS, scan(*terminus));
    EXPECT_TRUE(systemInventoryPath().empty());
    EXPECT_EQ(PLDM_SUCCESS, update(*terminus));
    EXPECT_TRUE(associations(*terminus).empty());
}

TEST_F(SharedSystemPathTest, topChassisAddedLaterRebindsTheTerminus)
{
    std::shared_ptr<Terminus> terminus = addTerminus(0x3C);
    EXPECT_EQ(PLDM_SUCCESS, scan(*terminus));
    EXPECT_EQ(PLDM_SUCCESS, update(*terminus));
    EXPECT_TRUE(associations(*terminus).empty());

    // Entity Manager publishes the topology record after the first scan.
    publishChassis0();
    sdbusplus::bus_t bus = sdbusplus::bus::new_default();
    sdbusplus::message_t msg = interfacesAdded(
        bus, platformPath + std::string("Topology/TopChassis"),
        pldm::em_device::topChassisIntf,
        {{"Name", std::string("TopChassis")},
         {"Chassis", std::string("Chassis_0")}});
    terminus->interfaceAdded(msg);

    EXPECT_EQ(chassis0Path, systemInventoryPath());
    EXPECT_EQ(chassis0Path, endpoint(*terminus));
}

TEST_F(SharedSystemPathTest, stateSensorKeepsItsInventoryOverride)
{
    constexpr pldm::tid_t tid = 0x38;
    std::string uuid("00000000-0000-0000-0000-000000000301");
    auto terminus = std::make_shared<Terminus>(
        tid, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid, terminusManager);
    termini[tid] = terminus;

    // CPU 1 defines container 10 and has inventory of its own.
    const std::string cpuPath =
        "/xyz/openbmc_project/inventory/system/processors/CPU_1";
    auto& manager = InventoryManager::get();
    manager.entityTree(tid).add(
        10, oem_nvidia::EntityId{EntityInfo{0, PLDM_ENTITY_PROC, 1}});
    // Typed as scan() records a Cpu object.
    manager.terminusData[tid].inventories.emplace_back(
        cpuPath, PLDM_ENTITY_LOGICAL | PLDM_ENTITY_PROC, 1);

    // Two MemoryController state sensors in it; Entity Manager gives the
    // first an inventory of its own.
    const std::string overridePath =
        "/xyz/openbmc_project/inventory/system/memory/DIMM_0";
    terminus->sensorAuxNameOverwriteTbl[0x210] = std::make_tuple(
        pldm::platform_mc::AuxiliaryNames{{{"en", "DIMM_0"}}}, overridePath);
    for (const uint16_t sensorId : {0x210, 0x211})
    {
        StateSetInfo info{
            EntityInfo{10, PLDM_ENTITY_MEMORY_CONTROLLER, 1},
            {StateSetData{PLDM_STATESET_ID_HEALTHSTATE,
                          PossibleStates{PLDM_STATESET_HEALTH_STATE_NORMAL}}}};
        std::string associationPath = systemInventoryPath();
        terminus->stateSensors.emplace_back(std::make_shared<StateSensor>(
            tid, false, sensorId, info, nullptr, associationPath, nullptr));
    }

    EXPECT_EQ(PLDM_SUCCESS, update(*terminus));

    auto endpointOf = [&terminus](size_t index) {
        const auto& stateSet =
            terminus->stateSensors.at(index)->stateSets.front();
        const auto assocs =
            stateSet->associationDefinitionsIntf->associations();
        return assocs.size() == 1 ? std::get<2>(assocs.front()) : std::string{};
    };
    // The override wins over the CPU redirection; without one, the sensor
    // moves to the CPU.
    EXPECT_EQ(overridePath, endpointOf(0));
    EXPECT_EQ(cpuPath, endpointOf(1));
}

TEST_F(SharedSystemPathTest, sysBusStateSensorMovesToTheModulesCpu)
{
    constexpr pldm::tid_t tid = 0x39;
    std::string uuid("00000000-0000-0000-0000-000000000302");
    auto terminus = std::make_shared<Terminus>(
        tid, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid, terminusManager);
    termini[tid] = terminus;

    // ProcessorModule 0 defines container 10: CPU 0 and a SYS_BUS (a CLink
    // port) side by side. The module and the CPU have inventory; the bus has
    // none, so it resolves to the module.
    const std::string modulePath =
        "/xyz/openbmc_project/inventory/system/chassis/ProcessorModule_0";
    const std::string cpuPath =
        "/xyz/openbmc_project/inventory/system/processors/CPU_0";
    auto& manager = InventoryManager::get();
    manager.entityTree(tid).add(
        10, oem_nvidia::EntityId{EntityInfo{0, PLDM_ENTITY_PROC_IO_MODULE, 0}},
        {oem_nvidia::EntityId{EntityInfo{10, PLDM_ENTITY_PROC, 0}},
         oem_nvidia::EntityId{EntityInfo{10, PLDM_ENTITY_SYS_BUS, 1}}});
    auto& inventories = manager.terminusData[tid].inventories;
    inventories.emplace_back(modulePath, PLDM_ENTITY_PROC_IO_MODULE, 0);
    inventories.emplace_back(cpuPath, PLDM_ENTITY_LOGICAL | PLDM_ENTITY_PROC,
                             0);
    ASSERT_EQ(std::vector<std::string>{modulePath},
              manager.findInventory(tid, oem_nvidia::EntityId{EntityInfo{
                                             10, PLDM_ENTITY_SYS_BUS, 1}}));

    StateSetInfo info{
        EntityInfo{10, PLDM_ENTITY_SYS_BUS, 1},
        {StateSetData{PLDM_STATESET_ID_HEALTHSTATE,
                      PossibleStates{PLDM_STATESET_HEALTH_STATE_NORMAL}}}};
    std::string associationPath = systemInventoryPath();
    terminus->stateSensors.emplace_back(std::make_shared<StateSensor>(
        tid, false, 0x220, info, nullptr, associationPath, nullptr));

    EXPECT_EQ(PLDM_SUCCESS, update(*terminus));

    // The sensor moves from the module to the CPU, a dedicated home for a
    // SYS_BUS, so its metric-report updates are not gated.
    EXPECT_EQ(cpuPath, endpoint(*terminus));
    EXPECT_FALSE(
        terminus->stateSensors.front()->isDefaultInventoryAssociated());
}

TEST_F(SharedSystemPathTest, sysBusStateSensorWithoutACpuStaysOnTheModule)
{
    // ProcessorModule 0 defines container 10 with a SYS_BUS and no CPU.
    constexpr pldm::tid_t tid = 0x3B;
    auto terminus = addSysBusTerminus(tid, 10);
    auto& manager = InventoryManager::get();
    manager.entityTree(tid).add(
        10, oem_nvidia::EntityId{EntityInfo{0, PLDM_ENTITY_PROC_IO_MODULE, 0}},
        {oem_nvidia::EntityId{EntityInfo{10, PLDM_ENTITY_SYS_BUS, 1}}});
    manager.terminusData[tid].inventories.emplace_back(
        modulePath, PLDM_ENTITY_PROC_IO_MODULE, 0);

    EXPECT_EQ(PLDM_SUCCESS, update(*terminus));

    // No CPU to move to: the sensor stays on the module, a fallback for a
    // SYS_BUS, and its metric-report updates stay gated.
    EXPECT_EQ(modulePath, endpoint(*terminus));
    EXPECT_TRUE(terminus->stateSensors.front()->isDefaultInventoryAssociated());
}

TEST_F(SharedSystemPathTest, sysBusStateSensorKeepsItsInventoryOverride)
{
    // As in sysBusStateSensorMovesToTheModulesCpu, with an inventory from
    // Entity Manager for the sensor.
    constexpr pldm::tid_t tid = 0x3C;
    auto terminus = addSysBusTerminus(tid, 10);
    auto& manager = InventoryManager::get();
    manager.entityTree(tid).add(
        10, oem_nvidia::EntityId{EntityInfo{0, PLDM_ENTITY_PROC_IO_MODULE, 0}},
        {oem_nvidia::EntityId{EntityInfo{10, PLDM_ENTITY_PROC, 0}},
         oem_nvidia::EntityId{EntityInfo{10, PLDM_ENTITY_SYS_BUS, 1}}});
    auto& inventories = manager.terminusData[tid].inventories;
    inventories.emplace_back(modulePath, PLDM_ENTITY_PROC_IO_MODULE, 0);
    inventories.emplace_back(moduleCpuPath,
                             PLDM_ENTITY_LOGICAL | PLDM_ENTITY_PROC, 0);
    const std::string overridePath =
        "/xyz/openbmc_project/inventory/system/chassis/ProcessorModule_0/"
        "Ports/CLink_0";
    terminus->sensorAuxNameOverwriteTbl[0x220] = std::make_tuple(
        pldm::platform_mc::AuxiliaryNames{{{"en", "CLink_0"}}}, overridePath);

    EXPECT_EQ(PLDM_SUCCESS, update(*terminus));

    // The override is not redirected to the CPU.
    EXPECT_EQ(overridePath, endpoint(*terminus));
}

TEST_F(SharedSystemPathTest, scanAddsTheProcessorsLinkedToACpu)
{
    // CPU_0, the object of the terminus's device, is found by the scan.
    // Its Associations link CPU_1 (and itself) as all_processors, and a
    // chassis by another reverse name. CPU_1 is taken with CPU_0's type and
    // instance, and with its own parent; CPU_0 is not taken twice and the
    // chassis not at all.
    constexpr pldm::tid_t tid = 0x3E;
    std::string uuid("00000000-0000-0000-0000-000000000304");
    auto terminus = std::make_shared<Terminus>(
        tid, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid, terminusManager);
    termini[tid] = terminus;
    ASSERT_NO_FATAL_FAILURE(makeDevice(*terminus, "CPU_0", 0x3E));

    const std::string cpu0Path =
        "/xyz/openbmc_project/inventory/system/processors/CPU_0";
    const std::string cpu1Path =
        "/xyz/openbmc_project/inventory/system/processors/CPU_1";
    const std::string otherChassis =
        "/xyz/openbmc_project/inventory/system/chassis/Chassis_9";
    constexpr auto assocDefIntf = "xyz.openbmc_project.Association.Definitions";
    using Associations =
        std::vector<std::tuple<std::string, std::string, std::string>>;
    inventory.addInterface(cpu0Path, "xyz.openbmc_project.Inventory.Item.Cpu",
                           {});
    inventory.addInterface(cpu0Path, oem_nvidia::instanceInterface,
                           {{oem_nvidia::instanceProperty, uint64_t{2}}});
    inventory.addInterface(
        cpu0Path, assocDefIntf,
        {{"Associations", Associations{{"", "all_processors", cpu1Path},
                                       {"", "all_processors", cpu0Path},
                                       {"", "all_chassis", otherChassis}}}});
    inventory.addInterface(
        cpu1Path + "/parent_chassis", "xyz.openbmc_project.Association",
        {{"endpoints", std::vector<std::string>{modulePath}}});
    size_t associationReads = 0;
    dbusAsyncMock::getProperty =
        [&associationReads](
            const std::string& path, const std::string& property,
            const std::string& interface, const std::string& service) {
            if (property == "Associations")
            {
                ++associationReads;
            }
            return pldm::utils::fakeInventory().getProperty(
                service, path, interface, property);
        };

    ASSERT_EQ(PLDM_SUCCESS, scan(*terminus));
    // CPU_0's Associations are read once; CPU_1 is not scanned for links.
    EXPECT_EQ(1U, associationReads);

    const auto& data = InventoryManager::get().terminusData[tid];
    const uint16_t cpuType = PLDM_ENTITY_LOGICAL | PLDM_ENTITY_PROC;
    const std::vector<InventoryManager::Inventory> expected{
        {cpu0Path, cpuType, 2}, {cpu1Path, cpuType, 2}};
    EXPECT_EQ(expected, data.inventories);
    ASSERT_TRUE(data.inventoryParents.contains(cpu1Path));
    EXPECT_EQ(modulePath, data.inventoryParents.at(cpu1Path));
    EXPECT_FALSE(data.inventoryParents.contains(cpu0Path));
}

TEST_F(SharedSystemPathTest, scanKeepsACpuWhoseAssociationsCannotBeRead)
{
    // A failed read of a CPU's Associations loses its linked processors
    // only: the CPU itself is still taken.
    constexpr pldm::tid_t tid = 0x3F;
    std::string uuid("00000000-0000-0000-0000-000000000305");
    auto terminus = std::make_shared<Terminus>(
        tid, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid, terminusManager);
    termini[tid] = terminus;
    ASSERT_NO_FATAL_FAILURE(makeDevice(*terminus, "CPU_0", 0x3F));

    const std::string cpuPath =
        "/xyz/openbmc_project/inventory/system/processors/CPU_0";
    inventory.addInterface(cpuPath, "xyz.openbmc_project.Inventory.Item.Cpu",
                           {});
    inventory.addInterface(cpuPath,
                           "xyz.openbmc_project.Association.Definitions", {});
    size_t associationReads = 0;
    dbusAsyncMock::getProperty =
        [&associationReads](
            const std::string& path, const std::string& property,
            const std::string& interface,
            const std::string& service) -> pldm::utils::PropertyValue {
        if (property == "Associations")
        {
            ++associationReads;
            throw std::runtime_error("fake Get");
        }
        return pldm::utils::fakeInventory().getProperty(service, path,
                                                        interface, property);
    };

    ASSERT_EQ(PLDM_SUCCESS, scan(*terminus));
    EXPECT_EQ(1U, associationReads);

    const std::vector<InventoryManager::Inventory>& inventories =
        InventoryManager::get().terminusData[tid].inventories;
    ASSERT_EQ(1U, inventories.size());
    EXPECT_EQ(cpuPath, std::get<0>(inventories.front()));
}

TEST_F(SharedSystemPathTest, scanBindsOnlyTheObjectsOfItsDevice)
{
    // Two boards: CX_0, the device of the terminus, and CX_1. Only CX_0 is
    // taken, and the record of CX_0 is loaded at it.
    constexpr pldm::tid_t tid = 0x40;
    std::string uuid("00000000-0000-0000-0000-000000000306");
    auto terminus = std::make_shared<Terminus>(
        tid, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid, terminusManager);
    termini[tid] = terminus;
    ASSERT_NO_FATAL_FAILURE(makeDevice(*terminus, "CX_0", 0x40));
    addPldmRecord(inventory, "CX_0");
    const std::string boardIntf = "xyz.openbmc_project.Inventory.Item.Board";
    inventory.addInterface(chassisOf("CX_0"), boardIntf, {});
    inventory.addInterface(chassisOf("CX_1"), boardIntf, {});

    ASSERT_EQ(PLDM_SUCCESS, scan(*terminus));
    const std::vector<InventoryManager::Inventory>& inventories =
        InventoryManager::get().terminusData[tid].inventories;
    ASSERT_EQ(1U, inventories.size());
    EXPECT_EQ(chassisOf("CX_0"), std::get<0>(inventories.front()));
    ASSERT_TRUE(terminus->sensorAuxNameOverwriteTbl.contains(100));
    EXPECT_EQ(chassisOf("CX_0"),
              std::get<1>(terminus->sensorAuxNameOverwriteTbl.at(100)));

    // Once the endpoint is no NvDevice, the terminus binds to nothing.
    inventory.addInterface(
        platformPath + std::string("CX_0"), pldm::em_device::nvDeviceIntf,
        {{"Name", std::string("CX_0")}, {"EID", uint64_t{0x41}}});
    terminusManager.unmapTid(tid);
    const pldm::MctpInfo unnamed(0x40, uuid, "usb", 1, std::nullopt,
                                 "mctp-over-usb", std::nullopt);
    ASSERT_EQ(terminusManager.mapTid(unnamed, tid), tid);
    ASSERT_EQ(PLDM_SUCCESS, scan(*terminus));
    EXPECT_TRUE(InventoryManager::get().terminusData[tid].inventories.empty());
}

TEST_F(SharedSystemPathTest, lateInventoryOfItsDeviceIsBoundByARescan)
{
    // The terminus initialises before EM publishes the board of its device.
    constexpr pldm::tid_t tid = 0x41;
    std::string uuid("00000000-0000-0000-0000-000000000307");
    auto terminus = std::make_shared<Terminus>(
        tid, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid, terminusManager);
    termini[tid] = terminus;
    ASSERT_NO_FATAL_FAILURE(makeDevice(*terminus, "CX_0", 0x41));
    ASSERT_EQ(PLDM_SUCCESS, scan(*terminus));
    EXPECT_TRUE(InventoryManager::get().terminusData[tid].inventories.empty());
    EXPECT_TRUE(terminus->deviceInventoryWarned);

    // The board arrives: its signal asks for a rescan, which binds it.
    const std::string boardIntf = "xyz.openbmc_project.Inventory.Item.Board";
    inventory.addInterface(chassisOf("CX_0"), boardIntf, {});
    sdbusplus::bus_t bus = sdbusplus::bus::new_default();
    sdbusplus::message_t msg =
        interfacesAdded(bus, chassisOf("CX_0"), boardIntf, {});
    terminus->interfaceAdded(msg);
    EXPECT_TRUE(terminus->needRefresh);

    ASSERT_EQ(PLDM_SUCCESS, scan(*terminus));
    const std::vector<InventoryManager::Inventory>& inventories =
        InventoryManager::get().terminusData[tid].inventories;
    ASSERT_EQ(1U, inventories.size());
    EXPECT_EQ(chassisOf("CX_0"), std::get<0>(inventories.front()));
    EXPECT_FALSE(terminus->deviceInventoryWarned);
}

TEST_F(SharedSystemPathTest, lateNvDeviceIsBoundByARescan)
{
    // The board of the device is published before its NvDevice.
    constexpr pldm::tid_t tid = 0x42;
    std::string uuid("00000000-0000-0000-0000-000000000308");
    auto terminus = std::make_shared<Terminus>(
        tid, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid, terminusManager);
    termini[tid] = terminus;
    const pldm::MctpInfo mctpInfo(0x42, uuid, "usb", 1, std::string("CX_0"),
                                  "mctp-over-usb", std::nullopt);
    ASSERT_EQ(terminusManager.mapTid(mctpInfo, tid), tid);
    const std::string boardIntf = "xyz.openbmc_project.Inventory.Item.Board";
    inventory.addInterface(chassisOf("CX_0"), boardIntf, {});
    ASSERT_EQ(PLDM_SUCCESS, scan(*terminus));
    EXPECT_TRUE(InventoryManager::get().terminusData[tid].inventories.empty());
    EXPECT_TRUE(terminus->deviceInventoryWarned);

    // The NvDevice and its record arrive: the signal of the NvDevice asks
    // for a rescan, which binds the board and loads the record at it.
    addNvDevice(inventory, "CX_0", 0x42);
    addPldmRecord(inventory, "CX_0");
    sdbusplus::bus_t bus = sdbusplus::bus::new_default();
    sdbusplus::message_t msg = interfacesAdded(
        bus, platformPath + std::string("CX_0"), pldm::em_device::nvDeviceIntf,
        {{"Name", std::string("CX_0")}, {"EID", uint64_t{0x42}}});
    terminus->interfaceAdded(msg);
    EXPECT_TRUE(terminus->needRefresh);

    ASSERT_EQ(PLDM_SUCCESS, scan(*terminus));
    const std::vector<InventoryManager::Inventory>& inventories =
        InventoryManager::get().terminusData[tid].inventories;
    ASSERT_EQ(1U, inventories.size());
    EXPECT_EQ(chassisOf("CX_0"), std::get<0>(inventories.front()));
    ASSERT_TRUE(terminus->sensorAuxNameOverwriteTbl.contains(100));
    EXPECT_EQ(chassisOf("CX_0"),
              std::get<1>(terminus->sensorAuxNameOverwriteTbl.at(100)));
    EXPECT_FALSE(terminus->deviceInventoryWarned);
}

/** @brief Publish a Cpu object at @p path with InstanceNumber @p instance,
 *         whose chassis association (EM's Cpu record relation) is
 *         @p chassis. */
void addCpu(pldm::utils::FakeInventory& inventory, const std::string& path,
            uint64_t instance, const std::string& chassis)
{
    using Associations =
        std::vector<std::tuple<std::string, std::string, std::string>>;
    inventory.addInterface(path, "xyz.openbmc_project.Inventory.Item.Cpu", {});
    inventory.addInterface(path, oem_nvidia::instanceInterface,
                           {{oem_nvidia::instanceProperty, instance}});
    inventory.addInterface(
        path, "xyz.openbmc_project.Association.Definitions",
        {{"Associations",
          Associations{{"chassis", "all_processors", chassis}}}});
}

/** @brief The paths of the inventory objects the last scan bound to
 *         @p tid, sorted. */
std::vector<std::string> boundPaths(pldm::tid_t tid)
{
    std::vector<std::string> paths =
        InventoryManager::get().terminusData[tid].inventories |
        std::views::elements<0> | std::ranges::to<std::vector>();
    std::ranges::sort(paths);
    return paths;
}

TEST_F(SharedSystemPathTest, scanBindsTheCpuOfAnHmcCpuModule)
{
    // As on an HMC: the device HGX_CPU_0 has no object of its own among
    // the scanned ones (component/HGX_CPU_0 is an Item.Chassis). It binds
    // its module and cpu/CPU_0, whose chassis is component/HGX_CPU_0, and
    // through that Cpu the component. It does not bind cpu/CPU_1 of the
    // other module, a Cpu linked to its component by another relation, or
    // a Cpu whose associations cannot be read.
    constexpr pldm::tid_t tid = 0x43;
    std::string uuid("00000000-0000-0000-0000-000000000309");
    auto terminus = std::make_shared<Terminus>(
        tid, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid, terminusManager);
    termini[tid] = terminus;
    InventoryManager& manager = InventoryManager::get();
    manager.setInstance(tid, 0);
    const pldm::MctpInfo mctpInfo(0x43, uuid, "usb", 1,
                                  std::string("HGX_CPU_0"), "mctp-over-usb",
                                  std::nullopt);
    ASSERT_EQ(terminusManager.mapTid(mctpInfo, tid), tid);
    addNvDevice(inventory, "HGX_CPU_0", 0x43, "board/HGX_ProcessorModule_0");

    const std::string root = pldm::em_device::systemRoot;
    const std::string module = root + "board/HGX_ProcessorModule_0";
    const std::string cpu0 = root + "cpu/CPU_0";
    const std::string component0 = root + "component/HGX_CPU_0";
    constexpr auto moduleIntf =
        "xyz.openbmc_project.Inventory.Item.ProcessorModule";
    inventory.addInterface(module, moduleIntf, {});
    inventory.addInterface(module, oem_nvidia::instanceInterface,
                           {{oem_nvidia::instanceProperty, uint64_t{0}}});
    inventory.addInterface(root + "board/HGX_ProcessorModule_1", moduleIntf,
                           {});
    inventory.addInterface(component0,
                           "xyz.openbmc_project.Inventory.Item.Chassis", {});
    addCpu(inventory, cpu0, 0, component0);
    addCpu(inventory, root + "cpu/CPU_1", 1, root + "component/HGX_CPU_1");
    const std::string otherRelation = root + "cpu/CPU_8";
    addCpu(inventory, otherRelation, 0, component0);
    inventory.addInterface(
        otherRelation, "xyz.openbmc_project.Association.Definitions",
        {{"Associations",
          std::vector<std::tuple<std::string, std::string, std::string>>{
              {"parent_chassis", "all_chassis", component0}}}});
    // Its Definitions cannot be read: no Associations value.
    const std::string unreadable = root + "cpu/CPU_9";
    addCpu(inventory, unreadable, 0, component0);
    inventory.addInterface(unreadable,
                           "xyz.openbmc_project.Association.Definitions", {});
    inventory.addInterface(module + "/aux_100", sensorAuxNameIntf,
                           {{"SensorId", uint64_t{100}},
                            {"AuxNames", std::vector<std::string>{"Module"}},
                            {"ParentObjPath", module}});

    ASSERT_EQ(PLDM_SUCCESS, scan(*terminus));
    EXPECT_EQ((std::vector<std::string>{module, component0, cpu0}),
              boundPaths(tid));
    // The configs of the device are loaded at its first object, the module.
    ASSERT_TRUE(terminus->sensorAuxNameOverwriteTbl.contains(100));
    EXPECT_EQ(module, std::get<1>(terminus->sensorAuxNameOverwriteTbl.at(100)));

    // The CPU of the module resolves to Cpu homes, so its sensors are not
    // on a fallback; the module resolves to the module.
    manager.entityTree(tid).add(
        10, oem_nvidia::EntityId{EntityInfo{0, PLDM_ENTITY_PROC_IO_MODULE, 0}},
        {oem_nvidia::EntityId{EntityInfo{10, PLDM_ENTITY_PROC, 0}}});
    const std::vector<pldm::dbus::ObjectPath> cpuHomes = manager.findInventory(
        tid, oem_nvidia::EntityId{EntityInfo{10, PLDM_ENTITY_PROC, 0}});
    EXPECT_EQ((std::vector<pldm::dbus::ObjectPath>{cpu0, component0}),
              cpuHomes);
    const std::vector<std::string> cpuHomePaths(cpuHomes.begin(),
                                                cpuHomes.end());
    EXPECT_FALSE(
        manager.isFallbackAssociation(tid, cpuHomePaths, PLDM_ENTITY_PROC));
    EXPECT_TRUE(manager.isFallbackAssociation(tid, {module}, PLDM_ENTITY_PROC));
}

TEST_F(SharedSystemPathTest, scanBindsEachC2CpuToItsOwnCpu)
{
    // As on the C2 BMC: CPU_0 and CPU_1 share ProcessorModule_0 (a plain
    // ParentChassis). Each binds the module and its own cpu/ and
    // component/ objects, never those of the other CPU.
    using Associations =
        std::vector<std::tuple<std::string, std::string, std::string>>;
    const std::string root = pldm::em_device::systemRoot;
    const std::string module = root + "board/ProcessorModule_0";
    inventory.addInterface(
        module, "xyz.openbmc_project.Inventory.Item.ProcessorModule", {});
    std::map<std::string, std::shared_ptr<Terminus>> cpus;
    for (const int index : {0, 1})
    {
        const std::string name = std::format("CPU_{}", index);
        const pldm::tid_t tid = 0x44 + index;
        std::string uuid("00000000-0000-0000-0000-00000000030A");
        cpus[name] = std::make_shared<Terminus>(
            tid, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid, terminusManager);
        termini[tid] = cpus[name];
        const pldm::MctpInfo mctpInfo(tid, uuid, "usb", 1, name,
                                      "mctp-over-usb", std::nullopt);
        ASSERT_EQ(terminusManager.mapTid(mctpInfo, tid), tid);
        addNvDevice(inventory, name, tid, "ProcessorModule_0");
        // component/CPU_n is an Item.Cpu too, linked to itself.
        const std::string component = std::format("{}component/{}", root, name);
        addCpu(inventory, component, index, component);
        inventory.addInterface(
            component, "xyz.openbmc_project.Association.Definitions",
            {{"Associations", Associations{{"chassis", "", component}}}});
        const std::string cpu = std::format("{}cpu/{}", root, name);
        addCpu(inventory, cpu, index, component);
    }

    for (const auto& [name, terminus] : cpus)
    {
        SCOPED_TRACE(name);
        ASSERT_EQ(PLDM_SUCCESS, scan(*terminus));
        const std::string component = std::format("{}component/{}", root, name);
        const std::string cpu = std::format("{}cpu/{}", root, name);
        EXPECT_EQ((std::vector<std::string>{module, component, cpu}),
                  boundPaths(terminus->getTid()));
        EXPECT_FALSE(InventoryManager::get().isFallbackAssociation(
            terminus->getTid(), {cpu}, PLDM_ENTITY_PROC));
    }
}

TEST_F(SharedSystemPathTest, scanBindsTheOwnObjectAndTheParentOfADevice)
{
    // As a CX9 on vr-nvl-bmc: chassis/CX_0 and its IO board. The configs
    // are loaded at the device's own object.
    constexpr pldm::tid_t tid = 0x46;
    std::string uuid("00000000-0000-0000-0000-00000000030B");
    auto terminus = std::make_shared<Terminus>(
        tid, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid, terminusManager);
    termini[tid] = terminus;
    const pldm::MctpInfo mctpInfo(0x46, uuid, "usb", 1, std::string("CX_0"),
                                  "mctp-over-usb", std::nullopt);
    ASSERT_EQ(terminusManager.mapTid(mctpInfo, tid), tid);
    addNvDevice(inventory, "CX_0", 0x46, "board/IO_Board_0");
    addPldmRecord(inventory, "CX_0");
    const std::string boardIntf = "xyz.openbmc_project.Inventory.Item.Board";
    const std::string ioBoard =
        std::string(pldm::em_device::systemRoot) + "board/IO_Board_0";
    inventory.addInterface(chassisOf("CX_0"), boardIntf, {});
    inventory.addInterface(ioBoard, boardIntf, {});

    ASSERT_EQ(PLDM_SUCCESS, scan(*terminus));
    EXPECT_EQ((std::vector<std::string>{ioBoard, chassisOf("CX_0")}),
              boundPaths(tid));
    ASSERT_TRUE(terminus->sensorAuxNameOverwriteTbl.contains(100));
    EXPECT_EQ(chassisOf("CX_0"),
              std::get<1>(terminus->sensorAuxNameOverwriteTbl.at(100)));
}

TEST_F(SharedSystemPathTest, sysBusStateSensorInACpuGoesToThatCpu)
{
    // ProcessorModules 0 and 1 define containers 10 and 11, each with a CPU.
    // The CPU of module 1 defines container 21, which holds the SYS_BUS. The
    // sensor goes to that CPU (CPU_1), not to the first CPU of the terminus
    // (CPU_0).
    constexpr pldm::tid_t tid = 0x3D;
    auto terminus = addSysBusTerminus(tid, 21);
    auto& tree = InventoryManager::get().entityTree(tid);
    tree.add(10,
             oem_nvidia::EntityId{EntityInfo{0, PLDM_ENTITY_PROC_IO_MODULE, 0}},
             {oem_nvidia::EntityId{EntityInfo{10, PLDM_ENTITY_PROC, 0}}});
    tree.add(11,
             oem_nvidia::EntityId{EntityInfo{0, PLDM_ENTITY_PROC_IO_MODULE, 1}},
             {oem_nvidia::EntityId{EntityInfo{11, PLDM_ENTITY_PROC, 0}}});
    tree.add(21, oem_nvidia::EntityId{EntityInfo{11, PLDM_ENTITY_PROC, 0}},
             {oem_nvidia::EntityId{EntityInfo{21, PLDM_ENTITY_SYS_BUS, 1}}});
    const std::string module1Path =
        "/xyz/openbmc_project/inventory/system/chassis/ProcessorModule_1";
    const std::string cpu1Path =
        "/xyz/openbmc_project/inventory/system/processors/CPU_1";
    auto& inventories = InventoryManager::get().terminusData[tid].inventories;
    inventories.emplace_back(modulePath, PLDM_ENTITY_PROC_IO_MODULE, 0);
    inventories.emplace_back(module1Path, PLDM_ENTITY_PROC_IO_MODULE, 1);
    inventories.emplace_back(moduleCpuPath,
                             PLDM_ENTITY_LOGICAL | PLDM_ENTITY_PROC, 0);
    inventories.emplace_back(cpu1Path, PLDM_ENTITY_LOGICAL | PLDM_ENTITY_PROC,
                             1);
    ASSERT_EQ(std::vector<std::string>{moduleCpuPath},
              InventoryManager::get().moduleProcessorInventory(tid));

    EXPECT_EQ(PLDM_SUCCESS, update(*terminus));

    EXPECT_EQ(cpu1Path, endpoint(*terminus));
    EXPECT_FALSE(
        terminus->stateSensors.front()->isDefaultInventoryAssociated());
}

/** @brief Numeric sensor @p id of entity (100, @p entityType, 1) of
 *         terminus @p tid, created without an inventory as
 *         addNumericSensor() does before a scan. */
std::shared_ptr<NumericSensor> nicNumericSensor(pldm::tid_t tid, uint16_t id,
                                                uint16_t entityType)
{
    auto pdr = std::make_shared<pldm_numeric_sensor_value_pdr>();
    pdr->sensor_id = id;
    pdr->entity_type = entityType;
    pdr->entity_instance_num = 1;
    pdr->container_id = 100;
    pdr->base_unit = PLDM_SENSOR_UNIT_DEGRESS_C;
    pdr->sensor_data_size = PLDM_SENSOR_DATA_SIZE_UINT8;
    pdr->range_field_format = PLDM_RANGE_FIELD_FORMAT_UINT8;
    pdr->resolution = 1.0f;
    std::string name = std::format("NicSensor_{}", id);
    std::string noPath;
    return std::make_shared<NumericSensor>(tid, false, pdr, name, noPath,
                                           nullptr);
}

TEST_F(SharedSystemPathTest, nicSensorsOfACx9KeepTheirNetworkAdapterLink)
{
    // CX_0 as it is on vr-nvl-bmc: sensors 300 and 50 of the Network
    // Controller, 500 and 400 of its OSFP cage, 100 of Ethernet port 1.
    // Sensor 5 of the card is a state sensor there; a numeric one shows
    // that the entity type decides.
    constexpr pldm::tid_t tid = 0x44;
    std::string uuid("00000000-0000-0000-0000-000000000309");
    auto terminus = std::make_shared<Terminus>(
        tid, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid, terminusManager);
    termini[tid] = terminus;
    ASSERT_NO_FATAL_FAILURE(makeDevice(*terminus, "CX_0", 0x44));
    const std::string record = platformPath + std::string("CX_0_PLDM");
    const std::string intf = pldm::em_device::pldmDeviceIntf;
    inventory.addInterface(record, intf,
                           {{"Name", std::string("CX_0_PLDM")},
                            {"NetworkAdapter", std::string("NIC_0")}});
    inventory.addInterface(
        record, intf + ".SensorAuxNames",
        {{"CX_0_Temp_0", uint64_t{300}},
         {"CX_0_Power_0", uint64_t{50}},
         {"CX_NIC_0_Port_0_Temp_0", uint64_t{500}},
         {"CX_NIC_0_Port_0_Voltage_0", uint64_t{400}},
         {"CX_NIC_0_Port_0_Bits", uint64_t{100}},
         {"CX_0", uint64_t{5}}});
    inventory.addInterface(chassisOf("CX_0"),
                           "xyz.openbmc_project.Inventory.Item.Board", {});
    const std::map<uint16_t, uint16_t> sensorTypes{
        {300, PLDM_ENTITY_NETWORK_CONTROLLER},
        {50, PLDM_ENTITY_NETWORK_CONTROLLER},
        {500, PLDM_ENTITY_OSFP},
        {400, PLDM_ENTITY_OSFP},
        {100, PLDM_ENTITY_ETHERNET},
        {5, PLDM_ENTITY_ADD_IN_CARD}};
    for (const auto& [id, type] : sensorTypes)
    {
        terminus->numericSensors.push_back(nicNumericSensor(tid, id, type));
    }

    const std::string chassisPath = chassisOf("CX_0");
    const Associations onChassis{{"chassis", "all_sensors", chassisPath}};
    const Associations linked{
        {"chassis", "all_sensors", chassisPath},
        {"network_adapter", "sensors", chassisPath + "/NetworkAdapters/NIC_0"}};
    auto expectLinks = [&terminus, &onChassis](const Associations& nic) {
        for (const std::shared_ptr<NumericSensor>& sensor :
             terminus->numericSensors)
        {
            const uint16_t type = std::get<1>(sensor->getEntityInfo());
            const bool ofNic = type == PLDM_ENTITY_NETWORK_CONTROLLER ||
                               type == PLDM_ENTITY_OSFP;
            EXPECT_EQ(ofNic ? nic : onChassis,
                      sensor->associationDefinitionsIntf->associations())
                << sensor->sensorId;
        }
    };

    ASSERT_EQ(PLDM_SUCCESS, scan(*terminus));
    ASSERT_EQ(PLDM_SUCCESS, update(*terminus));
    expectLinks(linked);

    // A re-bind, and a refresh after Entity Manager published the record
    // again, rebuild the associations: the link is there once.
    ASSERT_EQ(PLDM_SUCCESS, update(*terminus));
    expectLinks(linked);
    ASSERT_EQ(PLDM_SUCCESS, scan(*terminus));
    ASSERT_EQ(PLDM_SUCCESS, update(*terminus));
    expectLinks(linked);

    // Once the record names no NetworkAdapter, the next refresh drops it.
    inventory.addInterface(record, intf, {{"Name", std::string("CX_0_PLDM")}});
    ASSERT_EQ(PLDM_SUCCESS, scan(*terminus));
    ASSERT_EQ(PLDM_SUCCESS, update(*terminus));
    expectLinks(onChassis);
}

/** @brief CX_0 of vr-nvl-bmc (pdr_61) as a cx9_io device: numeric sensors
 *         300 and 50 of the Network Controller, 500 (module temperature)
 *         and 400 (voltage) of the OSFP cage and 100 of an Ethernet port;
 *         state sensors 5 of the card, 200 of an Ethernet port and 700
 *         (plug) of the OSFP cage. */
class PlugParentTest : public SharedSystemPathTest
{
  protected:
    PlugParentTest()
    {
        std::string uuid("00000000-0000-0000-0000-00000000030A");
        terminus = std::make_shared<Terminus>(
            tid, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid, terminusManager);
        termini[tid] = terminus;
        makeDevice(*terminus, "CX_0", tid);
        inventory.addInterface(
            platformPath + std::string("CX_0"), pldm::em_device::nvDeviceIntf,
            {{"Name", std::string("CX_0")},
             {"Kind", std::string("cx9_io")},
             {"EID", uint64_t{tid}}});
        const std::string record = platformPath + std::string("CX_0_PLDM");
        const std::string intf = pldm::em_device::pldmDeviceIntf;
        inventory.addInterface(record, intf,
                               {{"Name", std::string("CX_0_PLDM")},
                                {"NetworkAdapter", std::string("NIC_0")}});
        inventory.addInterface(
            record, intf + ".SensorAuxNames",
            {{"CX_0_Temp_0", uint64_t{300}},
             {"CX_0_Power_0", uint64_t{50}},
             {"CX_NIC_0_Port_0_Temp_0", uint64_t{500}},
             {"CX_NIC_0_Port_0_Voltage_0", uint64_t{400}},
             {"CX_NIC_0_Port_0_Bits", uint64_t{100}},
             {"CX_0", uint64_t{5}},
             {"Port_0", uint64_t{200}},
             {"CX_NIC_0_Port_0_Plug", uint64_t{700}}});
        inventory.addInterface(chassisPath,
                               "xyz.openbmc_project.Inventory.Item.Board", {});
        inventory.addInterface(plugParent, "xyz.openbmc_project.Inventory.Item",
                               {});
        for (const auto& [id, type] : numericTypes)
        {
            terminus->numericSensors.push_back(nicNumericSensor(tid, id, type));
        }
        for (const auto& [id, type] : stateTypes)
        {
            StateSetInfo info{
                EntityInfo{100, type, 1},
                {StateSetData{
                    PLDM_STATESET_ID_HEALTHSTATE,
                    PossibleStates{PLDM_STATESET_HEALTH_STATE_NORMAL}}}};
            std::string noPath;
            terminus->stateSensors.push_back(std::make_shared<StateSensor>(
                tid, false, id, info, nullptr, noPath, nullptr));
        }
    }

    /** Publish the PLDM_Policy of @p kind with the PlugParent @p parent. */
    void publishPolicy(const std::string& kind, const std::string& parent)
    {
        inventory.addInterface(platformPath + std::string("PLDM_Policy_CX9"),
                               pldm::em_device::pldmPolicyIntf,
                               {{"Name", std::string("PLDM_Policy_CX9")},
                                {"Kind", kind},
                                {"PlugParent", parent}});
    }

    /** Scan and bind the terminus, as a rebind or a refresh does. */
    void refresh()
    {
        ASSERT_EQ(PLDM_SUCCESS, scan(*terminus));
        ASSERT_EQ(PLDM_SUCCESS, update(*terminus));
    }

    /** Expect the OSFP sensors on @p osfpParent and the others on the
     *  chassis of CX_0. */
    void expectParents(const std::string& osfpParent) const
    {
        for (const std::shared_ptr<NumericSensor>& sensor :
             terminus->numericSensors)
        {
            const uint16_t type = std::get<1>(sensor->getEntityInfo());
            Associations expected{
                {"chassis", "all_sensors",
                 type == PLDM_ENTITY_OSFP ? osfpParent : chassisPath}};
            // The network adapter link stays as it is.
            if (type != PLDM_ENTITY_ETHERNET)
            {
                expected.emplace_back("network_adapter", "sensors",
                                      chassisPath + "/NetworkAdapters/NIC_0");
            }
            EXPECT_EQ(expected,
                      sensor->associationDefinitionsIntf->associations())
                << sensor->sensorId;
        }
        for (const std::shared_ptr<StateSensor>& sensor :
             terminus->stateSensors)
        {
            const uint16_t type = std::get<1>(sensor->getEntityInfo());
            const Associations assocs =
                sensor->stateSets.front()
                    ->associationDefinitionsIntf->associations();
            ASSERT_EQ(1U, assocs.size()) << sensor->sensorId;
            EXPECT_EQ(type == PLDM_ENTITY_OSFP ? osfpParent : chassisPath,
                      std::get<2>(assocs.front()))
                << sensor->sensorId;
        }
    }

    static constexpr pldm::tid_t tid = 0x45;
    const std::string chassisPath = chassisOf("CX_0");
    const std::string plugParent = chassisOf("HGX_OSFP_Board_0");
    const std::map<uint16_t, uint16_t> numericTypes{
        {300, PLDM_ENTITY_NETWORK_CONTROLLER},
        {50, PLDM_ENTITY_NETWORK_CONTROLLER},
        {500, PLDM_ENTITY_OSFP},
        {400, PLDM_ENTITY_OSFP},
        {100, PLDM_ENTITY_ETHERNET}};
    const std::map<uint16_t, uint16_t> stateTypes{{5, PLDM_ENTITY_ADD_IN_CARD},
                                                  {200, PLDM_ENTITY_ETHERNET},
                                                  {700, PLDM_ENTITY_OSFP}};
    std::shared_ptr<Terminus> terminus;
};

TEST_F(PlugParentTest, osfpSensorsGoToThePlugParentOfThePolicy)
{
    publishPolicy("cx9_io", "HGX_OSFP_Board_0");
    ASSERT_NO_FATAL_FAILURE(refresh());
    expectParents(plugParent);

    // A rebind, and a refresh after Entity Manager published the records
    // again, keep them there.
    ASSERT_EQ(PLDM_SUCCESS, update(*terminus));
    expectParents(plugParent);
    ASSERT_NO_FATAL_FAILURE(refresh());
    expectParents(plugParent);

    // Once the policy is for another kind, the next refresh moves them
    // back to the chassis.
    publishPolicy("gpu", "HGX_OSFP_Board_0");
    ASSERT_NO_FATAL_FAILURE(refresh());
    expectParents(chassisPath);
}

TEST_F(PlugParentTest, sensorsOfADeviceWithoutAPolicyStayOnItsChassis)
{
    ASSERT_NO_FATAL_FAILURE(refresh());
    expectParents(chassisPath);
}

TEST_F(PlugParentTest, sensorsStayOnTheChassisWithoutThePlugParentObject)
{
    publishPolicy("cx9_io", "No_Such_Board");
    ASSERT_NO_FATAL_FAILURE(refresh());
    expectParents(chassisPath);
}

} // namespace
