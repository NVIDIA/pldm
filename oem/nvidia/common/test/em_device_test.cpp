/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION &
 * AFFILIATES. All rights reserved. SPDX-License-Identifier: Apache-2.0
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "common/test/mocked_utils.hpp"
#include "oem/nvidia/common/em_device.hpp"

#include <map>
#include <optional>
#include <string>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

using namespace pldm::em_device;
using pldm::utils::PropertyMap;
using ::testing::_;
using ::testing::Invoke;
using ::testing::Return;

namespace
{

constexpr auto emService = "xyz.openbmc_project.EntityManager";

pldm::utils::GetSubTreeResponse subtreeOf(const std::vector<std::string>& paths,
                                          const std::string& intf)
{
    pldm::utils::GetSubTreeResponse subtree;
    for (const auto& path : paths)
    {
        subtree.emplace_back(
            path, std::vector<std::pair<std::string, std::vector<std::string>>>{
                      {emService, {intf}}});
    }
    return subtree;
}

/** @brief A mock D-Bus with NvDevice records at @p paths, and records of
 *         other interfaces at @p others (interface -> paths), whose
 *         properties are looked up as "<path>|<interface>". */
class EmDeviceDevices : public ::testing::Test
{
  protected:
    void publish(const std::vector<std::string>& paths,
                 std::map<std::string, PropertyMap> properties,
                 std::map<std::string, std::vector<std::string>> others = {})
    {
        props = std::move(properties);
        others[nvDeviceIntf] = paths;
        // entity-manager records come from entity-manager, anything else (the
        // Inventory.Item objects) from the ObjectMapper
        auto subtree = [others](const std::string&, int,
                                const std::vector<std::string>& i) {
            auto it = i.empty() ? others.end() : others.find(i.front());
            if (it == others.end())
            {
                return pldm::utils::GetSubTreeResponse{};
            }
            return subtreeOf(it->second, it->first);
        };
        EXPECT_CALL(dbus, getEmSubtree(_, _, _))
            .WillRepeatedly(Invoke(subtree));
        EXPECT_CALL(dbus, getSubtree(_, _, _)).WillRepeatedly(Invoke(subtree));
        EXPECT_CALL(dbus, getEmProperties(_, _))
            .WillRepeatedly(Invoke([this](const char* path, const char* intf) {
                auto it = props.find(std::string(path) + "|" + intf);
                if (it == props.end())
                {
                    throw std::runtime_error("no such interface");
                }
                return it->second;
            }));
    }

    MockdBusHandler dbus;
    std::map<std::string, PropertyMap> props;
};

} // namespace

TEST_F(EmDeviceDevices, mergesTheTwoRecordsOfADevice)
{
    // records are visited in path order: the topology item comes first
    const std::string topo = "/inventory/platform/HGX_CPU_0";
    const std::string entity = "/inventory/system/board/HGX_IRoT_CPU_0";
    publish({topo, entity},
            {{topo + "|" + nvDeviceIntf,
              {{"Name", std::string("HGX_CPU_0")},
               {"Kind", std::string("cpu")},
               {"Instance", uint64_t{0}},
               {"ParentChassis", std::string("HGX_ProcessorModule_0")}}},
             {topo + "|" + transportIntf, {{"Medium", std::string("usb")}}},
             {entity + "|" + nvDeviceIntf,
              {{"Name", std::string("HGX_CPU_0")},
               {"Kind", std::string("cpu")},
               {"InstanceNumber", uint64_t{0}},
               {"EID", uint64_t{14}}}},
             {entity + "|" + transportIntf, {{"Medium", std::string("i2c")}}}});

    auto out = devices(dbus);
    ASSERT_EQ(1U, out.size());
    EXPECT_EQ("HGX_CPU_0", out[0].name);
    EXPECT_EQ("cpu", out[0].kind);
    EXPECT_EQ("HGX_ProcessorModule_0", out[0].parentChassis);
    // taken from the second record, the first lacks it
    EXPECT_EQ(std::optional<uint64_t>(14), out[0].eid);
    EXPECT_EQ(std::optional<uint64_t>(0), out[0].instance);
    // the transport of the first record wins
    EXPECT_EQ("usb", out[0].medium);

    auto byName = deviceByName("HGX_CPU_0", dbus);
    ASSERT_TRUE(byName);
    EXPECT_EQ(std::optional<uint64_t>(14), byName->eid);
    EXPECT_FALSE(deviceByName("HGX_CPU_1", dbus));
}

TEST(EmDevicePathSegment, sanitisesLikeEntityManager)
{
    EXPECT_EQ("HGX_CPU_0", dbusPathSegment("HGX_CPU_0"));
    EXPECT_EQ("HGX_CX_9_0", dbusPathSegment("HGX_CX-9_0"));
    EXPECT_EQ("NVSwitch_0_1", dbusPathSegment("NVSwitch 0.1"));
    EXPECT_EQ("", dbusPathSegment(""));
}

TEST(EmDeviceInventoryObject, isNamedInAnyCategoryOfTheSystem)
{
    const std::string name = "HGX_CX-9_0";
    for (const char* path :
         {"/xyz/openbmc_project/inventory/system/chassis/HGX_CX_9_0",
          "/xyz/openbmc_project/inventory/system/board/HGX_CX_9_0",
          "/xyz/openbmc_project/inventory/system/component/HGX_CX_9_0"})
    {
        EXPECT_TRUE(isSystemObjectNamed(path, name)) << path;
    }
    for (const char* path :
         {// the raw name is not a path segment EM publishes
          "/xyz/openbmc_project/inventory/system/chassis/HGX_CX-9_0",
          // no category, a deeper object, outside the system inventory
          "/xyz/openbmc_project/inventory/system/HGX_CX_9_0",
          "/xyz/openbmc_project/inventory/system/chassis/X/HGX_CX_9_0",
          "/xyz/openbmc_project/inventory/HGX_CX_9_0/HGX_CX_9_0",
          "/xyz/openbmc_project/inventory/system/chassis/HGX_CX_9_01"})
    {
        EXPECT_FALSE(isSystemObjectNamed(path, name)) << path;
    }
    EXPECT_FALSE(isSystemObjectNamed(
        "/xyz/openbmc_project/inventory/system/chassis/", ""));
}

TEST(EmDeviceInventoryObject, isTheParentChassisWithOrWithoutTypePrefix)
{
    const std::string module =
        "/xyz/openbmc_project/inventory/system/board/HGX_ProcessorModule_0";
    // type-prefixed: that object of the system inventory only
    EXPECT_TRUE(isParentChassisObject(module, "board/HGX_ProcessorModule_0"));
    EXPECT_FALSE(isParentChassisObject(
        "/xyz/openbmc_project/inventory/system/chassis/HGX_ProcessorModule_0",
        "board/HGX_ProcessorModule_0"));
    EXPECT_FALSE(isParentChassisObject(module, "board/"));
    // its leaf as EM writes it into a path
    EXPECT_TRUE(isParentChassisObject(
        "/xyz/openbmc_project/inventory/system/board/HGX_Module_0",
        "board/HGX-Module.0"));
    EXPECT_FALSE(isParentChassisObject(
        "/xyz/openbmc_project/inventory/system/board/HGX-Module.0",
        "board/HGX-Module.0"));
    // plain: an object of that name in any category
    EXPECT_TRUE(isParentChassisObject(module, "HGX_ProcessorModule_0"));
    EXPECT_TRUE(isParentChassisObject(
        "/xyz/openbmc_project/inventory/system/chassis/ProcessorModule_0",
        "ProcessorModule_0"));
    EXPECT_FALSE(isParentChassisObject(module, "ProcessorModule_0"));
    EXPECT_FALSE(isParentChassisObject(module, ""));
}

TEST_F(EmDeviceDevices, keepsTheFirstValueOnConflict)
{
    const std::string a = "/inventory/a/HGX_CPU_0";
    const std::string b = "/inventory/b/HGX_CPU_0";
    publish({a, b},
            {{a + "|" + nvDeviceIntf,
              {{"Name", std::string("HGX_CPU_0")},
               {"Kind", std::string("cpu")},
               {"Instance", uint64_t{0}},
               {"EID", uint64_t{14}},
               {"ParentChassis", std::string("HGX_ProcessorModule_0")}}},
             {b + "|" + nvDeviceIntf,
              {{"Name", std::string("HGX_CPU_0")},
               {"Kind", std::string("gpu")},
               {"Instance", uint64_t{1}},
               {"EID", uint64_t{24}},
               {"ParentChassis", std::string("HGX_ProcessorModule_1")}}}});

    auto out = devices(dbus);
    ASSERT_EQ(1U, out.size());
    EXPECT_EQ("cpu", out[0].kind);
    EXPECT_EQ("HGX_ProcessorModule_0", out[0].parentChassis);
    EXPECT_EQ(std::optional<uint64_t>(14), out[0].eid);
    EXPECT_EQ(std::optional<uint64_t>(0), out[0].instance);
}

TEST_F(EmDeviceDevices, dropsAnEidOutOfRange)
{
    const std::string broadcast = "/inventory/platform/HGX_GPU_0";
    const std::string wide = "/inventory/platform/HGX_GPU_1";
    const std::string last = "/inventory/platform/HGX_GPU_2";
    const std::string unnamed = "/inventory/platform/Unnamed";
    publish({broadcast, wide, last, unnamed},
            {{broadcast + "|" + nvDeviceIntf,
              {{"Name", std::string("HGX_GPU_0")},
               {"Kind", std::string("gpu")},
               {"EID", uint64_t{0xFF}}}},
             {wide + "|" + nvDeviceIntf,
              {{"Name", std::string("HGX_GPU_1")},
               {"Kind", std::string("gpu")},
               {"EID", uint64_t{264}}}},
             {last + "|" + nvDeviceIntf,
              {{"Name", std::string("HGX_GPU_2")},
               {"Kind", std::string("gpu")},
               {"EID", uint64_t{0xFE}}}},
             {unnamed + "|" + nvDeviceIntf, {{"Kind", std::string("gpu")}}}});

    auto out = devices(dbus);
    ASSERT_EQ(3U, out.size());
    EXPECT_EQ("HGX_GPU_0", out[0].name);
    EXPECT_FALSE(out[0].eid);
    EXPECT_EQ("HGX_GPU_1", out[1].name);
    EXPECT_FALSE(out[1].eid);
    // the largest EID a device can have
    EXPECT_EQ("HGX_GPU_2", out[2].name);
    EXPECT_EQ(std::optional<uint64_t>(0xFE), out[2].eid);
}

TEST_F(EmDeviceDevices, dropsAnInvalidInstance)
{
    const std::string negative = "/inventory/platform/HGX_CPU_0";
    const std::string fraction = "/inventory/platform/HGX_CPU_1";
    const std::string text = "/inventory/platform/HGX_CPU_2";
    const std::string array = "/inventory/platform/HGX_CPU_3";
    const std::string large = "/inventory/platform/HGX_CPU_4";
    publish({negative, fraction, text, array, large},
            {{negative + "|" + nvDeviceIntf,
              {{"Name", std::string("HGX_CPU_0")},
               {"Kind", std::string("cpu")},
               {"EID", uint64_t{14}},
               {"Instance", int64_t{-1}}}},
             // an invalid Instance falls back to InstanceNumber
             {fraction + "|" + nvDeviceIntf,
              {{"Name", std::string("HGX_CPU_1")},
               {"Kind", std::string("cpu")},
               {"EID", uint64_t{15}},
               {"Instance", 1.5},
               {"InstanceNumber", uint64_t{1}}}},
             {text + "|" + nvDeviceIntf,
              {{"Name", std::string("HGX_CPU_2")},
               {"Kind", std::string("cpu")},
               {"EID", uint64_t{16}},
               {"InstanceNumber", std::string("2")}}},
             {array + "|" + nvDeviceIntf,
              {{"Name", std::string("HGX_CPU_3")},
               {"Kind", std::string("cpu")},
               {"EID", uint64_t{17}},
               {"Instance", std::vector<uint64_t>{3}}}},
             // Instance is not bounded like an EID
             {large + "|" + nvDeviceIntf,
              {{"Name", std::string("HGX_CPU_4")},
               {"Kind", std::string("cpu")},
               {"Instance", uint64_t{0x10000}}}}});

    auto out = devices(dbus);
    ASSERT_EQ(5U, out.size());
    // the record is kept with the rest of its fields
    EXPECT_EQ("HGX_CPU_0", out[0].name);
    EXPECT_EQ("cpu", out[0].kind);
    EXPECT_EQ(std::optional<uint64_t>(14), out[0].eid);
    EXPECT_FALSE(out[0].instance);
    EXPECT_EQ("HGX_CPU_1", out[1].name);
    EXPECT_EQ(std::optional<uint64_t>(15), out[1].eid);
    EXPECT_EQ(std::optional<uint64_t>(1), out[1].instance);
    // a string, even a numeric one, is dropped
    EXPECT_EQ("HGX_CPU_2", out[2].name);
    EXPECT_EQ(std::optional<uint64_t>(16), out[2].eid);
    EXPECT_FALSE(out[2].instance);
    // a value of a non-number type
    EXPECT_EQ("HGX_CPU_3", out[3].name);
    EXPECT_EQ(std::optional<uint64_t>(17), out[3].eid);
    EXPECT_FALSE(out[3].instance);
    EXPECT_EQ("HGX_CPU_4", out[4].name);
    EXPECT_EQ(std::optional<uint64_t>(0x10000), out[4].instance);
}

TEST_F(EmDeviceDevices, dropsAValueOfAnArrayType)
{
    // Every array type a property can have is no number: the value is
    // dropped and the rest of the record is read.
    const std::string bytes = "/inventory/platform/HGX_FPGA_0";
    const std::string strings = "/inventory/platform/HGX_FPGA_1";
    publish({bytes, strings},
            {{bytes + "|" + nvDeviceIntf,
              {{"Name", std::string("HGX_FPGA_0")},
               {"Kind", std::string("fpga")},
               {"EID", std::vector<uint8_t>{0x10}},
               {"Instance", std::vector<std::string>{"1"}}}},
             {bytes + "|" + transportIntf, {{"Medium", std::string("spi")}}},
             {strings + "|" + nvDeviceIntf,
              {{"Name", std::string("HGX_FPGA_1")},
               {"EID", uint64_t{0x11}},
               {"InstanceNumber", std::vector<uint8_t>{}}}}});

    auto out = devices(dbus);
    ASSERT_EQ(2U, out.size());
    EXPECT_EQ("HGX_FPGA_0", out[0].name);
    EXPECT_EQ("fpga", out[0].kind);
    EXPECT_FALSE(out[0].eid);
    EXPECT_FALSE(out[0].instance);
    EXPECT_EQ("spi", out[0].medium);
    EXPECT_EQ("HGX_FPGA_1", out[1].name);
    EXPECT_EQ(std::optional<uint64_t>(0x11), out[1].eid);
    EXPECT_FALSE(out[1].instance);

    // A device whose EID is dropped is found by name, but has no EID.
    auto dev = deviceByName("HGX_FPGA_0", dbus);
    ASSERT_TRUE(dev);
    EXPECT_FALSE(dev->eid);
}

TEST_F(EmDeviceDevices, takesAValidValueFromTheSecondRecordAfterAnInvalidOne)
{
    const std::string a = "/inventory/a/HGX_CPU_0";
    const std::string b = "/inventory/b/HGX_CPU_0";
    publish({a, b}, {{a + "|" + nvDeviceIntf,
                      {{"Name", std::string("HGX_CPU_0")},
                       {"Instance", std::string("x")},
                       {"EID", -1.0}}},
                     {b + "|" + nvDeviceIntf,
                      {{"Name", std::string("HGX_CPU_0")},
                       {"InstanceNumber", uint64_t{4}},
                       {"EID", uint64_t{14}}}}});

    auto out = devices(dbus);
    ASSERT_EQ(1U, out.size());
    // the invalid values of the first record count as absent, not as a
    // conflict that keeps the first
    EXPECT_EQ(std::optional<uint64_t>(4), out[0].instance);
    EXPECT_EQ(std::optional<uint64_t>(14), out[0].eid);
}

TEST_F(EmDeviceDevices, mergesTheTransportOfTheTwoRecords)
{
    // the first record of each device is the one under /inventory/a
    const std::string noTransport = "/inventory/a/HGX_GPU_0";
    const std::string gpuEntity = "/inventory/b/HGX_GPU_0";
    const std::string fpga = "/inventory/a/HGX_FPGA_0";
    const std::string fpgaEntity = "/inventory/b/HGX_FPGA_0";
    publish(
        {fpga, noTransport, fpgaEntity, gpuEntity},
        {{noTransport + "|" + nvDeviceIntf,
          {{"Name", std::string("HGX_GPU_0")}}},
         {gpuEntity + "|" + nvDeviceIntf, {{"Name", std::string("HGX_GPU_0")}}},
         {gpuEntity + "|" + transportIntf, {{"Medium", std::string("usb")}}},
         {fpga + "|" + nvDeviceIntf, {{"Name", std::string("HGX_FPGA_0")}}},
         {fpga + "|" + transportIntf, {{"Medium", std::string("spi")}}},
         {fpgaEntity + "|" + nvDeviceIntf,
          {{"Name", std::string("HGX_FPGA_0")}}},
         {fpgaEntity + "|" + transportIntf, {{"Medium", std::string("i2c")}}}});

    auto out = devices(dbus);
    ASSERT_EQ(2U, out.size());
    // devices are listed in the path order of their first record; the
    // medium of the first record wins
    EXPECT_EQ("HGX_FPGA_0", out[0].name);
    EXPECT_EQ("spi", out[0].medium);
    // a first record without a .Transport interface takes it from the second
    EXPECT_EQ("HGX_GPU_0", out[1].name);
    EXPECT_EQ("usb", out[1].medium);
}

TEST_F(EmDeviceDevices, readsTheTransportMedium)
{
    const std::string spi = "/inventory/platform/HGX_FPGA_0";
    const std::string bare = "/inventory/platform/HGX_GPU_0";
    publish(
        {spi, bare},
        {{spi + "|" + nvDeviceIntf, {{"Name", std::string("HGX_FPGA_0")}}},
         {spi + "|" + transportIntf, {{"Medium", std::string("spi")}}},
         // no .Transport child interface
         {bare + "|" + nvDeviceIntf, {{"Name", std::string("HGX_GPU_0")}}}});

    auto out = devices(dbus);
    ASSERT_EQ(2U, out.size());
    EXPECT_EQ("HGX_FPGA_0", out[0].name);
    EXPECT_EQ("spi", out[0].medium);
    EXPECT_EQ("HGX_GPU_0", out[1].name);
    EXPECT_EQ("", out[1].medium);
}

using EmDevicePlatformPrefix = EmDeviceDevices;

TEST_F(EmDevicePlatformPrefix, isTakenFromTheFirstReadableRecord)
{
    const std::string unreadable = "/inventory/platform/A/DevicePrefix";
    const std::string record = "/inventory/platform/B/DevicePrefix";
    const std::string later = "/inventory/platform/C/DevicePrefix";
    publish({},
            {{record + "|" + devicePrefixIntf,
              {{"Name", std::string("DevicePrefix")},
               {"Prefix", std::string("HGX_")}}},
             {later + "|" + devicePrefixIntf,
              {{"Name", std::string("DevicePrefix")},
               {"Prefix", std::string("XYZ_")}}}},
            {{devicePrefixIntf, {unreadable, record, later}}});
    EXPECT_EQ("HGX_", platformPrefix(dbus));
}

TEST_F(EmDevicePlatformPrefix, isEmptyWhenTheFirstReadableRecordHasNone)
{
    // a readable record without a Prefix is the platform's record all the
    // same: the platform has no prefix
    const std::string record = "/inventory/platform/A/DevicePrefix";
    const std::string later = "/inventory/platform/B/DevicePrefix";
    publish({},
            {{record + "|" + devicePrefixIntf,
              {{"Name", std::string("DevicePrefix")}}},
             {later + "|" + devicePrefixIntf,
              {{"Name", std::string("DevicePrefix")},
               {"Prefix", std::string("HGX_")}}}},
            {{devicePrefixIntf, {record, later}}});
    EXPECT_EQ("", platformPrefix(dbus));
}

TEST_F(EmDevicePlatformPrefix, isEmptyWithoutARecord)
{
    publish({}, {});
    EXPECT_EQ("", platformPrefix(dbus));
}

using EmDeviceTopChassis = EmDeviceDevices;

TEST_F(EmDeviceTopChassis, isTheChassisOfTheFirstReadableRecord)
{
    const std::string unreadable = "/inventory/platform/A/TopChassis";
    const std::string record = "/inventory/platform/B/TopChassis";
    const std::string later = "/inventory/platform/C/TopChassis";
    publish({},
            {{record + "|" + topChassisIntf,
              {{"Name", std::string("TopChassis")},
               {"Chassis", std::string("HGX_Chassis_0")}}},
             {later + "|" + topChassisIntf,
              {{"Name", std::string("TopChassis")},
               {"Chassis", std::string("Chassis_0")}}}},
            {{topChassisIntf, {unreadable, record, later}}});
    EXPECT_EQ("/xyz/openbmc_project/inventory/system/chassis/HGX_Chassis_0",
              topChassisPath(dbus));
}

TEST_F(EmDeviceTopChassis, isSanitisedAsEntityManagerNamesItsPath)
{
    const std::string record = "/inventory/platform/A/TopChassis";
    publish({},
            {{record + "|" + topChassisIntf,
              {{"Name", std::string("TopChassis")},
               {"Chassis", std::string("HGX Chassis-0")}}}},
            {{topChassisIntf, {record}}});
    EXPECT_EQ("/xyz/openbmc_project/inventory/system/chassis/HGX_Chassis_0",
              topChassisPath(dbus));
}

TEST_F(EmDeviceTopChassis, isEmptyWhenTheFirstReadableRecordHasNone)
{
    const std::string record = "/inventory/platform/A/TopChassis";
    const std::string later = "/inventory/platform/B/TopChassis";
    publish(
        {},
        {{record + "|" + topChassisIntf, {{"Name", std::string("TopChassis")}}},
         {later + "|" + topChassisIntf,
          {{"Name", std::string("TopChassis")},
           {"Chassis", std::string("Chassis_0")}}}},
        {{topChassisIntf, {record, later}}});
    EXPECT_EQ("", topChassisPath(dbus));
}

TEST_F(EmDeviceTopChassis, isEmptyWithoutARecord)
{
    publish({}, {});
    EXPECT_EQ("", topChassisPath(dbus));
}

namespace
{

Device cpu(const std::string& name, uint64_t instance,
           const std::string& parentChassis)
{
    Device dev;
    dev.name = name;
    dev.kind = "cpu";
    dev.instance = instance;
    dev.parentChassis = parentChassis;
    return dev;
}

} // namespace

TEST(EmDeviceTerminusConfig, numbersTheTwoCpusOfOneModule)
{
    // C2 BMC: both CPUs are on ProcessorModule_0; no platform prefix
    const std::vector<Device> devs{cpu("CPU_0", 0, "ProcessorModule_0"),
                                   cpu("CPU_1", 1, "ProcessorModule_0")};

    std::optional<TerminusConfig> c0 = terminusConfig(devs[0], devs, "");
    ASSERT_TRUE(c0);
    EXPECT_EQ("ProcessorModule_0", c0->name);
    EXPECT_EQ(0, c0->instance);
    EXPECT_EQ(0, c0->cpuIndex);
    std::optional<TerminusConfig> c1 = terminusConfig(devs[1], devs, "");
    ASSERT_TRUE(c1);
    EXPECT_EQ("ProcessorModule_0", c1->name);
    EXPECT_EQ(1, c1->instance);
    EXPECT_EQ(1, c1->cpuIndex);
}

TEST(EmDeviceTerminusConfig, stripsTheTypeAndPlatformPrefixOfTheModule)
{
    // HMC: one CPU per module, the module type-prefixed; a GPU on the same
    // module is no CPU to count
    Device gpu = cpu("HGX_GPU_0", 0, "board/HGX_ProcessorModule_1");
    gpu.kind = "gpu";
    const std::vector<Device> devs{
        gpu, cpu("HGX_CPU_0", 0, "board/HGX_ProcessorModule_0"),
        cpu("HGX_CPU_1", 1, "board/HGX_ProcessorModule_1")};

    std::optional<TerminusConfig> c0 = terminusConfig(devs[1], devs, "HGX_");
    ASSERT_TRUE(c0);
    EXPECT_EQ("ProcessorModule_0", c0->name);
    EXPECT_EQ(0, c0->instance);
    EXPECT_EQ(0, c0->cpuIndex);
    std::optional<TerminusConfig> c1 = terminusConfig(devs[2], devs, "HGX_");
    ASSERT_TRUE(c1);
    EXPECT_EQ("ProcessorModule_1", c1->name);
    EXPECT_EQ(1, c1->instance);
    EXPECT_EQ(0, c1->cpuIndex);
    EXPECT_FALSE(terminusConfig(gpu, devs, "HGX_"));
}

TEST(EmDeviceTerminusConfig, numbersTheCpusOfEachModuleByInstance)
{
    // two modules of two CPUs, listed out of order
    const std::vector<Device> devs{cpu("CPU_3", 3, "ProcessorModule_1"),
                                   cpu("CPU_1", 1, "ProcessorModule_0"),
                                   cpu("CPU_2", 2, "ProcessorModule_1"),
                                   cpu("CPU_0", 0, "ProcessorModule_0")};

    std::map<std::string, std::pair<std::string, uint16_t>> got;
    for (const auto& dev : devs)
    {
        std::optional<TerminusConfig> config = terminusConfig(dev, devs, "");
        ASSERT_TRUE(config) << dev.name;
        got.emplace(dev.name, std::pair{config->name, config->cpuIndex});
    }
    const std::map<std::string, std::pair<std::string, uint16_t>> want{
        {"CPU_0", {"ProcessorModule_0", 0}},
        {"CPU_1", {"ProcessorModule_0", 1}},
        {"CPU_2", {"ProcessorModule_1", 0}},
        {"CPU_3", {"ProcessorModule_1", 1}}};
    EXPECT_EQ(want, got);
}

TEST(EmDeviceTerminusConfig, groupsTheCpusOfAModuleWithOrWithoutTypePrefix)
{
    const std::vector<Device> devs{
        cpu("HGX_CPU_0", 0, "board/HGX_ProcessorModule_0"),
        cpu("HGX_CPU_1", 1, "HGX_ProcessorModule_0")};

    std::optional<TerminusConfig> c0 = terminusConfig(devs[0], devs, "HGX_");
    std::optional<TerminusConfig> c1 = terminusConfig(devs[1], devs, "HGX_");
    ASSERT_TRUE(c0);
    ASSERT_TRUE(c1);
    EXPECT_EQ("ProcessorModule_0", c0->name);
    EXPECT_EQ("ProcessorModule_0", c1->name);
    EXPECT_EQ(0, c0->cpuIndex);
    EXPECT_EQ(1, c1->cpuIndex);
}

TEST(EmDeviceTerminusConfig, ordersCpusOfTheSameInstanceByName)
{
    const std::vector<Device> devs{cpu("CPU_B", 0, "ProcessorModule_0"),
                                   cpu("CPU_A", 0, "ProcessorModule_0")};

    std::optional<TerminusConfig> a = terminusConfig(devs[1], devs, "");
    std::optional<TerminusConfig> b = terminusConfig(devs[0], devs, "");
    ASSERT_TRUE(a);
    ASSERT_TRUE(b);
    EXPECT_EQ(0, a->cpuIndex);
    EXPECT_EQ(1, b->cpuIndex);
}

TEST(EmDeviceTerminusConfig, ordersCpusByInstanceBeforeName)
{
    // the names sort the other way round than the instances
    const std::vector<Device> devs{cpu("CPU_A", 1, "ProcessorModule_0"),
                                   cpu("CPU_B", 0, "ProcessorModule_0")};

    std::optional<TerminusConfig> a = terminusConfig(devs[0], devs, "");
    std::optional<TerminusConfig> b = terminusConfig(devs[1], devs, "");
    ASSERT_TRUE(a);
    ASSERT_TRUE(b);
    EXPECT_EQ(1, a->cpuIndex);
    EXPECT_EQ(0, b->cpuIndex);
}

TEST(EmDeviceTerminusConfig, needsAModuleWithThePlatformPrefix)
{
    for (const auto& parent :
         {"", "board/", "ProcessorModule_0", "board/HGX_", "HGX_"})
    {
        const std::vector<Device> devs{cpu("HGX_CPU_0", 0, parent)};
        EXPECT_FALSE(terminusConfig(devs[0], devs, "HGX_")) << parent;
    }
    // without a platform prefix, only an empty module gives no name
    const std::vector<Device> devs{cpu("CPU_0", 0, "")};
    EXPECT_FALSE(terminusConfig(devs[0], devs, ""));
}

TEST(EmDeviceTerminusConfig, boundsTheInstance)
{
    std::vector<Device> devs{cpu("HGX_CPU_0", 65535, "HGX_ProcessorModule_0")};
    std::optional<TerminusConfig> config =
        terminusConfig(devs[0], devs, "HGX_");
    ASSERT_TRUE(config);
    EXPECT_EQ(65535, config->instance);

    devs[0].instance = 65536;
    EXPECT_FALSE(terminusConfig(devs[0], devs, "HGX_"));
}

TEST(EmDevicePldmDevice, readsTheRecordThroughTheGivenBus)
{
    const std::string path = "/inventory/platform/HGX_CPU_0_PLDM";
    const std::string base(pldmDeviceIntf);
    const std::map<std::string, PropertyMap> props{
        {path + "|" + base,
         {{"Name", std::string("HGX_CPU_0_PLDM")},
          {"FirmwareName", std::string("HGX_FW_CPU_0")},
          {"PortMaxSpeedMBps", uint64_t{50000}}}},
        {path + "|" + base + ".UpdateableComponents",
         {{"HGX_FW_CPU_0", uint64_t{1}}}},
        {path + "|" + base + ".FWInventoryOnlyComponent",
         {{"HGX_FW_CPU_0_ROM", uint64_t{2}}, {"TooBig", uint64_t{65536}}}},
        {path + "|" + base + ".SensorAuxNames",
         {{"HGX_CPU_0_TEMP_0", uint64_t{7}}, {"Bad", std::string("x")}}},
        {path + "|" + base + ".DownstreamDevices",
         {{"Optical_Transceiver_0", uint64_t{1}}}},
        {path + "|" + base + ".Ports",
         {{"3", std::string("HGX_CPU_0_Port_0")},
          {"x", std::string("skipped")},
          {"4", uint64_t{1}}}}};

    MockdBusHandler dbus;
    EXPECT_CALL(dbus, getEmSubtree(_, _, _))
        .WillRepeatedly(Return(subtreeOf({path}, pldmDeviceIntf)));
    EXPECT_CALL(dbus, getEmProperties(_, _))
        .WillRepeatedly(Invoke([&props](const char* p, const char* intf) {
            auto it = props.find(std::string(p) + "|" + intf);
            if (it == props.end())
            {
                throw std::runtime_error("no such interface");
            }
            return it->second;
        }));

    auto record = pldmDevice("HGX_CPU_0", dbus);
    ASSERT_TRUE(record);
    EXPECT_EQ("HGX_FW_CPU_0", record->firmwareName);
    EXPECT_EQ(std::optional<uint64_t>(50000), record->portMaxSpeed);
    EXPECT_EQ((std::map<uint16_t, std::string>{{1, "HGX_FW_CPU_0"},
                                               {2, "HGX_FW_CPU_0_ROM"}}),
              record->components);
    EXPECT_EQ(std::set<uint16_t>{2}, record->inventoryOnly);
    EXPECT_EQ((std::map<uint16_t, std::string>{{7, "HGX_CPU_0_TEMP_0"}}),
              record->auxNames);
    EXPECT_EQ((std::map<uint16_t, std::string>{{3, "HGX_CPU_0_Port_0"}}),
              record->ports);
    EXPECT_EQ((std::map<uint16_t, std::string>{{1, "Optical_Transceiver_0"}}),
              record->downstreamDevices);

    EXPECT_FALSE(pldmDevice("HGX_CPU_1", dbus));
}

using EmDeviceSensorRoles = EmDeviceDevices;

namespace
{

const std::string rolesRecord = "/inventory/platform/HGX_CPU_0_PLDM";

/** @brief The properties of the PLDMDevice record of HGX_CPU_0, with the
 *         SensorRoles child interface @p roles when given. */
std::map<std::string, PropertyMap> recordWithRoles(
    std::optional<PropertyMap> roles)
{
    const std::string base(pldmDeviceIntf);
    std::map<std::string, PropertyMap> props{
        {rolesRecord + "|" + base, {{"Name", std::string("HGX_CPU_0_PLDM")}}}};
    if (roles)
    {
        props.emplace(rolesRecord + "|" + base + ".SensorRoles",
                      std::move(*roles));
    }
    return props;
}

} // namespace

TEST_F(EmDeviceSensorRoles, readsEveryRole)
{
    publish({},
            recordWithRoles(PropertyMap{
                {"primary_temperature_sensor", std::string("TempLimit_0")},
                {"primary_power_control", std::string("TDPPowerNonvolatile_0")},
                {"primary_power_sensor", std::string("EnforcedEDPc_0")},
                {"primary_cpupower_sensor", std::string("CpuPower_0")}}),
            {{pldmDeviceIntf, {rolesRecord}}});

    auto record = pldmDevice("HGX_CPU_0", dbus);
    ASSERT_TRUE(record);
    EXPECT_EQ((std::map<std::string, std::string>{
                  {primaryTemperatureSensor, "TempLimit_0"},
                  {primaryPowerControl, "TDPPowerNonvolatile_0"},
                  {primaryPowerSensor, "EnforcedEDPc_0"},
                  {primaryCpupowerSensor, "CpuPower_0"}}),
              record->sensorRoles);
}

TEST_F(EmDeviceSensorRoles, hasNoRolesWithoutSensorRoles)
{
    publish({}, recordWithRoles(std::nullopt),
            {{pldmDeviceIntf, {rolesRecord}}});

    auto record = pldmDevice("HGX_CPU_0", dbus);
    ASSERT_TRUE(record);
    EXPECT_TRUE(record->sensorRoles.empty());
}

TEST_F(EmDeviceSensorRoles, skipsARoleThatIsNotANonEmptyString)
{
    publish({},
            recordWithRoles(PropertyMap{
                {"primary_temperature_sensor", uint64_t{7}},
                {"primary_power_control", std::string()},
                {"primary_power_sensor", true},
                {"primary_cpupower_sensor", std::string("CpuPower_0")}}),
            {{pldmDeviceIntf, {rolesRecord}}});

    auto record = pldmDevice("HGX_CPU_0", dbus);
    ASSERT_TRUE(record);
    EXPECT_EQ((std::map<std::string, std::string>{
                  {primaryCpupowerSensor, "CpuPower_0"}}),
              record->sensorRoles);
}

TEST_F(EmDeviceSensorRoles, ignoresAnUnknownRole)
{
    publish({},
            recordWithRoles(PropertyMap{
                {"primary_fan_sensor", std::string("Fan_0")},
                {"Primary_Temperature_Sensor", std::string("Temp_1")},
                {"primary_temperature_sensor", std::string("TempLimit_0")}}),
            {{pldmDeviceIntf, {rolesRecord}}});

    auto record = pldmDevice("HGX_CPU_0", dbus);
    ASSERT_TRUE(record);
    EXPECT_EQ((std::map<std::string, std::string>{
                  {primaryTemperatureSensor, "TempLimit_0"}}),
              record->sensorRoles);
}

using EmDevicePolicy = EmDeviceDevices;

namespace
{

const std::string osfpBoard =
    "/xyz/openbmc_project/inventory/system/chassis/HGX_OSFP_Board_0";

/** @brief The properties of the topology records of the ConnectX devices
 *         HGX_ConnectX_0 and HGX_ConnectX_1 and of their PLDMDevice records,
 *         with the PLDM_Policy records @p policies at /inventory/policy/<n>.
 */
std::map<std::string, PropertyMap> cx9WithPolicies(
    const std::vector<PropertyMap>& policies)
{
    std::map<std::string, PropertyMap> props;
    for (const auto* name : {"HGX_ConnectX_0", "HGX_ConnectX_1"})
    {
        const std::string topo = std::string("/inventory/platform/") + name;
        props[topo + "|" + nvDeviceIntf] = {{"Name", std::string(name)},
                                            {"Kind", std::string("cx9_io")}};
        props[topo + "_PLDM|" + pldmDeviceIntf] = {
            {"Name", std::string(name) + "_PLDM"}};
    }
    for (size_t i = 0; i < policies.size(); ++i)
    {
        props["/inventory/policy/" + std::to_string(i) + "|" + pldmPolicyIntf] =
            policies[i];
    }
    return props;
}

std::map<std::string, std::vector<std::string>> cx9Records(size_t policies)
{
    std::vector<std::string> policyPaths;
    policyPaths.reserve(policies);
    for (size_t i = 0; i < policies; ++i)
    {
        policyPaths.push_back("/inventory/policy/" + std::to_string(i));
    }
    return {{pldmDeviceIntf,
             {"/inventory/platform/HGX_ConnectX_0_PLDM",
              "/inventory/platform/HGX_ConnectX_1_PLDM"}},
            {pldmPolicyIntf, policyPaths},
            {"xyz.openbmc_project.Inventory.Item", {osfpBoard}}};
}

} // namespace

TEST_F(EmDevicePolicy, hasNoPolicyWithoutARecord)
{
    publish({"/inventory/platform/HGX_ConnectX_0",
             "/inventory/platform/HGX_ConnectX_1"},
            cx9WithPolicies({}), cx9Records(0));

    auto record = pldmDevice("HGX_ConnectX_0", dbus);
    ASSERT_TRUE(record);
    EXPECT_FALSE(record->linkStateOnNetworkAdapter);
    EXPECT_TRUE(record->plugParentPath.empty());
}

TEST_F(EmDevicePolicy, appliesThePolicyOfTheKindToEveryDevice)
{
    publish({"/inventory/platform/HGX_ConnectX_0",
             "/inventory/platform/HGX_ConnectX_1"},
            cx9WithPolicies({{{"Kind", std::string("cx9_io")},
                              {"Devices", std::vector<std::string>{}},
                              {"LinkStateOnNetworkAdapter", true},
                              {"PlugParent", std::string("HGX_OSFP_Board_0")}},
                             // another kind
                             {{"Kind", std::string("gpu")},
                              {"LinkStateOnNetworkAdapter", false},
                              {"PlugParent", std::string("HGX_GPU_0")}}}),
            cx9Records(2));

    for (const auto* name : {"HGX_ConnectX_0", "HGX_ConnectX_1"})
    {
        auto record = pldmDevice(name, dbus);
        ASSERT_TRUE(record) << name;
        EXPECT_TRUE(record->linkStateOnNetworkAdapter) << name;
        EXPECT_EQ(osfpBoard, record->plugParentPath) << name;
    }
}

TEST_F(EmDevicePolicy, aPolicyThatNamesTheDeviceWinsOverOneForTheKind)
{
    publish({"/inventory/platform/HGX_ConnectX_0",
             "/inventory/platform/HGX_ConnectX_1"},
            cx9WithPolicies(
                {// listed first, so the order of the records is not what
                 // decides
                 {{"Kind", std::string("cx9_io")},
                  {"Devices", std::vector<std::string>{"HGX_ConnectX_0"}},
                  {"LinkStateOnNetworkAdapter", false}},
                 {{"Kind", std::string("cx9_io")},
                  {"Devices", std::vector<std::string>{}},
                  {"LinkStateOnNetworkAdapter", true},
                  {"PlugParent", std::string("HGX_OSFP_Board_0")}}}),
            cx9Records(2));

    auto named = pldmDevice("HGX_ConnectX_0", dbus);
    ASSERT_TRUE(named);
    EXPECT_FALSE(named->linkStateOnNetworkAdapter);
    // what the named policy leaves unset comes from the one for the kind
    EXPECT_EQ(osfpBoard, named->plugParentPath);

    auto other = pldmDevice("HGX_ConnectX_1", dbus);
    ASSERT_TRUE(other);
    EXPECT_TRUE(other->linkStateOnNetworkAdapter);
}

TEST_F(EmDevicePolicy, aPlugParentWithoutAnObjectIsDropped)
{
    publish({"/inventory/platform/HGX_ConnectX_0",
             "/inventory/platform/HGX_ConnectX_1"},
            cx9WithPolicies({{{"Kind", std::string("cx9_io")},
                              {"PlugParent", std::string("No_Such_Board")}}}),
            cx9Records(1));

    auto record = pldmDevice("HGX_ConnectX_0", dbus);
    ASSERT_TRUE(record);
    EXPECT_TRUE(record->plugParentPath.empty());
}
