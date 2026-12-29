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

#include "libpldm/firmware_update.h"

#include "common/types.hpp"
#include "common/utils.hpp"

#include <sdbusplus/exception.hpp>

#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include <gtest/gtest.h>

#ifdef DBusHandler
#undef DBusHandler
#endif

namespace pldm::utils
{

/** @brief Serves canned mapper/property responses to the em_config unit.
 *
 *  getEmSubtree returns (or throws) a configurable response.
 *  getEmProperties is keyed by "<objPath>|<interface>"; a missing
 *  key throws, which is also how the Components<N> probe loop terminates.
 */
class EmConfigTestDBusHandler : public DBusHandler
{
  public:
    static void reset()
    {
        subtreeResponse().clear();
        throwGetSubtree() = false;
        reachable() = true;
        propsByKey().clear();
        propertyByKey().clear();
    }

    static void setSubtreeResponse(const GetSubTreeResponse& response)
    {
        subtreeResponse() = response;
    }

    static void setThrowGetSubtree(bool value)
    {
        throwGetSubtree() = value;
    }

    static void setReachable(bool value)
    {
        reachable() = value;
    }

    bool emReachable() const override
    {
        return reachable();
    }

    static void setProps(const std::string& objPath, const std::string& intf,
                         const PropertyMap& props)
    {
        propsByKey()[objPath + "|" + intf] = props;
    }

    /** @brief Serves a single-property Get() response, keyed by
     *         "<objPath>|<intf>|<prop>"; a missing key throws, which is how
     *         fetchConfiguredByPath()'s "unpublished" case is modeled. */
    static void setProperty(const std::string& objPath, const std::string& intf,
                            const std::string& prop, const PropertyValue& value)
    {
        propertyByKey()[objPath + "|" + intf + "|" + prop] = value;
    }

    GetSubTreeResponse getEmSubtree(
        const std::string&, int, const std::vector<std::string>&) const override
    {
        if (throwGetSubtree())
        {
            throw sdbusplus::exception::SdBusError(EIO, "mock getEmSubtree");
        }
        return subtreeResponse();
    }

    PropertyMap getEmProperties(const char* objPath,
                                const char* dbusInterface) const override
    {
        auto it = propsByKey().find(
            std::string(objPath) + "|" + std::string(dbusInterface));
        if (it == propsByKey().end())
        {
            throw sdbusplus::exception::SdBusError(EIO, "mock GetAll");
        }
        return it->second;
    }

    PropertyValue getDbusPropertyVariant(
        const char* /*service*/, const char* objPath, const char* dbusProp,
        const char* dbusInterface) const override
    {
        return getDbusPropertyVariant(objPath, dbusProp, dbusInterface);
    }

    PropertyValue getDbusPropertyVariant(
        const char* objPath, const char* dbusProp,
        const char* dbusInterface) const override
    {
        auto it = propertyByKey().find(
            std::string(objPath) + "|" + std::string(dbusInterface) + "|" +
            std::string(dbusProp));
        if (it == propertyByKey().end())
        {
            throw sdbusplus::exception::SdBusError(EIO, "mock Get");
        }
        return it->second;
    }

  private:
    static GetSubTreeResponse& subtreeResponse()
    {
        static GetSubTreeResponse response{};
        return response;
    }

    static bool& reachable()
    {
        static bool value = true;
        return value;
    }

    static bool& throwGetSubtree()
    {
        static bool value = false;
        return value;
    }

    static std::map<std::string, PropertyMap>& propsByKey()
    {
        static std::map<std::string, PropertyMap> props{};
        return props;
    }

    static std::map<std::string, PropertyValue>& propertyByKey()
    {
        static std::map<std::string, PropertyValue> props{};
        return props;
    }
};

} // namespace pldm::utils

#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wkeyword-macro"
#endif
#define DBusHandler EmConfigTestDBusHandler
#ifdef __clang__
#pragma clang diagnostic pop
#endif
#include "fw-update/em_config.cpp" // NOLINT(bugprone-suspicious-include)
#undef DBusHandler

namespace
{

using namespace pldm;
using namespace pldm::fw_update;
using pldm::utils::EmConfigTestDBusHandler;

constexpr auto fwDeviceIntf =
    "xyz.openbmc_project.Configuration.PLDMFirmwareDevice";
constexpr auto devPath = "/xyz/openbmc_project/inventory/system/dev0";

MctpInfo makeMctpInfo(eid mctpEid, const std::optional<std::string>& name)
{
    MctpInfo info{};
    std::get<eid>(info) = mctpEid;
    std::get<std::optional<std::string>>(info) = name;
    return info;
}

class EmConfigInternalTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        EmConfigTestDBusHandler::reset();
    }

    void TearDown() override
    {
        EmConfigTestDBusHandler::reset();
    }
};

TEST_F(EmConfigInternalTest, targetNameForEidEmptyConfigurations)
{
    Configurations configurations;
    EXPECT_EQ(em_config::targetNameForEid(configurations, 12), "");
}

TEST_F(EmConfigInternalTest, targetNameForEidResolvesMatchingEid)
{
    Configurations configurations;
    configurations.emplace("/em/dev0", makeMctpInfo(12, "ERoT_GPU_0"));
    configurations.emplace("/em/dev1", makeMctpInfo(13, "ERoT_GPU_1"));
    EXPECT_EQ(em_config::targetNameForEid(configurations, 12), "ERoT_GPU_0");
    EXPECT_EQ(em_config::targetNameForEid(configurations, 13), "ERoT_GPU_1");
}

TEST_F(EmConfigInternalTest, targetNameForEidUnmatchedEidReturnsEmpty)
{
    Configurations configurations;
    configurations.emplace("/em/dev0", makeMctpInfo(12, "ERoT_GPU_0"));
    EXPECT_EQ(em_config::targetNameForEid(configurations, 99), "");
}

TEST_F(EmConfigInternalTest, targetNameForEidNamelessEntryReturnsEmpty)
{
    Configurations configurations;
    configurations.emplace("/em/dev0", makeMctpInfo(12, std::nullopt));
    EXPECT_EQ(em_config::targetNameForEid(configurations, 12), "");
}

TEST_F(EmConfigInternalTest, fetchComponentInfoUnresolvedNameReturnsNullopt)
{
    Configurations configurations;
    EXPECT_EQ(em_config::fetchComponentInfo(configurations, 12), std::nullopt);
}

TEST_F(EmConfigInternalTest, fetchComponentInfoSubtreeThrowReturnsNullopt)
{
    Configurations configurations;
    configurations.emplace("/em/dev0", makeMctpInfo(12, "ERoT_GPU_0"));
    EmConfigTestDBusHandler::setThrowGetSubtree(true);
    EXPECT_EQ(em_config::fetchComponentInfo(configurations, 12), std::nullopt);
}

TEST_F(EmConfigInternalTest, fetchComponentInfoNoMatchingEntryReturnsNullopt)
{
    Configurations configurations;
    configurations.emplace("/em/dev0", makeMctpInfo(12, "ERoT_GPU_0"));

    // Entry 0: empty service map — skipped.
    // Entry 1: props read throws (no canned props) — skipped.
    // Entry 2: no MCTPTargetName property — skipped.
    // Entry 3: MCTPTargetName has a non-string type — skipped.
    // Entry 4: MCTPTargetName differs — skipped.
    EmConfigTestDBusHandler::setSubtreeResponse({
        {"/em/empty", {}},
        {"/em/throws", {{"svc", {fwDeviceIntf}}}},
        {"/em/noname", {{"svc", {fwDeviceIntf}}}},
        {"/em/wrongtype", {{"svc", {fwDeviceIntf}}}},
        {"/em/other", {{"svc", {fwDeviceIntf}}}},
    });
    EmConfigTestDBusHandler::setProps("/em/noname", fwDeviceIntf,
                                      {{"Type", std::string("PLDMDevice")}});
    EmConfigTestDBusHandler::setProps("/em/wrongtype", fwDeviceIntf,
                                      {{"MCTPTargetName", uint8_t{7}}});
    EmConfigTestDBusHandler::setProps(
        "/em/other", fwDeviceIntf,
        {{"MCTPTargetName", std::string("ERoT_GPU_1")}});

    EXPECT_EQ(em_config::fetchComponentInfo(configurations, 12), std::nullopt);
}

TEST_F(EmConfigInternalTest, fetchComponentInfoMatchWithoutComponents)
{
    Configurations configurations;
    configurations.emplace("/em/dev0", makeMctpInfo(12, "ERoT_GPU_0"));

    EmConfigTestDBusHandler::setSubtreeResponse(
        {{devPath, {{"svc", {fwDeviceIntf}}}}});
    EmConfigTestDBusHandler::setProps(
        devPath, fwDeviceIntf, {{"MCTPTargetName", std::string("ERoT_GPU_0")}});
    // No Components0 child interface — probe loop ends immediately.

    auto info = em_config::fetchComponentInfo(configurations, 12);
    ASSERT_TRUE(info.has_value());
    EXPECT_TRUE(info->emComponents.empty());
    EXPECT_TRUE(info->idNameMap.empty());
}

TEST_F(EmConfigInternalTest, fetchComponentInfoUnpacksComponents)
{
    Configurations configurations;
    configurations.emplace("/em/dev0", makeMctpInfo(12, "ERoT_GPU_0"));

    EmConfigTestDBusHandler::setSubtreeResponse(
        {{devPath, {{"svc", {fwDeviceIntf}}}}});
    EmConfigTestDBusHandler::setProps(
        devPath, fwDeviceIntf, {{"MCTPTargetName", std::string("ERoT_GPU_0")}});

    const std::string base = std::string(fwDeviceIntf) + ".Components";

    // Components0: fully specified, associations zipped, UpdateOnly set.
    EmConfigTestDBusHandler::setProps(
        devPath, base + "0",
        {{"Name", std::string("GPU_FW")},
         {"ComponentIdentifier", uint16_t{1}},
         {"Manufacturer", std::string("ACME")},
         {"AssociationForward",
          std::vector<std::string>{"inventory", "activation"}},
         {"AssociationBackward",
          std::vector<std::string>{"activation_target", "software"}},
         {"AssociationEndpoint",
          std::vector<std::string>{"/inv/gpu0", "/sw/gpu0"}},
         {"UpdateOnly", true}});

    // Components1: missing Name — skipped.
    EmConfigTestDBusHandler::setProps(devPath, base + "1",
                                      {{"ComponentIdentifier", uint16_t{2}}});

    // Components2: Name has wrong type — skipped.
    EmConfigTestDBusHandler::setProps(
        devPath, base + "2",
        {{"Name", uint8_t{3}}, {"ComponentIdentifier", uint16_t{3}}});

    // Components3: identifier published as uint64.
    EmConfigTestDBusHandler::setProps(
        devPath, base + "3",
        {{"Name", std::string("C64")}, {"ComponentIdentifier", uint64_t{4}}});

    // Components4: identifier published as uint32.
    EmConfigTestDBusHandler::setProps(
        devPath, base + "4",
        {{"Name", std::string("C32")}, {"ComponentIdentifier", uint32_t{5}}});

    // Components5: identifier published as int64.
    EmConfigTestDBusHandler::setProps(
        devPath, base + "5",
        {{"Name", std::string("CI64")}, {"ComponentIdentifier", int64_t{6}}});

    // Components6: identifier published as double.
    EmConfigTestDBusHandler::setProps(
        devPath, base + "6",
        {{"Name", std::string("CD")}, {"ComponentIdentifier", double{7.0}}});

    // Components7: identifier has an unsupported type — skipped.
    EmConfigTestDBusHandler::setProps(
        devPath, base + "7",
        {{"Name", std::string("CB")}, {"ComponentIdentifier", true}});

    // Components8: wrong-typed Manufacturer/associations/UpdateOnly fall
    // back to defaults; mismatched association array lengths zip to the
    // shortest.
    EmConfigTestDBusHandler::setProps(
        devPath, base + "8",
        {{"Name", std::string("CDefaults")},
         {"ComponentIdentifier", uint16_t{9}},
         {"Manufacturer", uint8_t{1}},
         {"AssociationForward", std::vector<std::string>{"fwd0", "fwd1"}},
         {"AssociationBackward", std::vector<std::string>{"bwd0"}},
         {"AssociationEndpoint", std::string("not-a-list")},
         {"UpdateOnly", std::string("yes")}});

    // Components9: empty property map — terminates the probe loop.
    EmConfigTestDBusHandler::setProps(devPath, base + "9", {});

    auto info = em_config::fetchComponentInfo(configurations, 12);
    ASSERT_TRUE(info.has_value());

    // Skipped: 1 (no Name), 2 (bad Name), 7 (bad identifier type).
    EXPECT_EQ(info->emComponents.size(), 6u);
    EXPECT_EQ(info->idNameMap.size(), 6u);

    const auto& [name0, assocs0, manufacturer0, updateOnly0] =
        info->emComponents.at(1);
    EXPECT_EQ(name0, "GPU_FW");
    EXPECT_EQ(manufacturer0, "ACME");
    EXPECT_TRUE(updateOnly0);
    ASSERT_EQ(assocs0.size(), 2u);
    EXPECT_EQ(assocs0[0], std::make_tuple(std::string("inventory"),
                                          std::string("activation_target"),
                                          std::string("/inv/gpu0")));
    EXPECT_EQ(assocs0[1], std::make_tuple(std::string("activation"),
                                          std::string("software"),
                                          std::string("/sw/gpu0")));
    EXPECT_EQ(info->idNameMap.at(1), "GPU_FW");

    EXPECT_EQ(std::get<0>(info->emComponents.at(4)), "C64");
    EXPECT_EQ(std::get<0>(info->emComponents.at(5)), "C32");
    EXPECT_EQ(std::get<0>(info->emComponents.at(6)), "CI64");
    EXPECT_EQ(std::get<0>(info->emComponents.at(7)), "CD");

    const auto& [name8, assocs8, manufacturer8, updateOnly8] =
        info->emComponents.at(9);
    EXPECT_EQ(name8, "CDefaults");
    EXPECT_EQ(manufacturer8, "NVIDIA"); // wrong-typed Manufacturer → default
    EXPECT_FALSE(updateOnly8);          // wrong-typed UpdateOnly → default
    EXPECT_TRUE(assocs8.empty());       // endpoint list unreadable → zip to 0
}

TEST_F(EmConfigInternalTest, fetchComponentInfoUnpacksDownstreamDeviceEntry)
{
    Configurations configurations;
    configurations.emplace("/em/dev0", makeMctpInfo(12, "CX_0"));

    EmConfigTestDBusHandler::setSubtreeResponse(
        {{devPath, {{"svc", {fwDeviceIntf}}}}});
    EmConfigTestDBusHandler::setProps(
        devPath, fwDeviceIntf, {{"MCTPTargetName", std::string("CX_0")}});

    const std::string base = std::string(fwDeviceIntf) + ".Components";
    EmConfigTestDBusHandler::setProps(devPath, base + "0",
                                      {{"Name", std::string("FW_CX_0")},
                                       {"ComponentIdentifier", uint16_t{1}}});
    EmConfigTestDBusHandler::setProps(
        devPath, base + "1",
        {{"Name", std::string("Optical_Transceiver_0")},
         {"ComponentIdentifier", uint64_t{65535}},
         {"DownstreamDeviceIndex", uint64_t{1}},
         {"ManufacturerNameSource", std::string("VendorPN")},
         {"AssociationForward", std::vector<std::string>{"network_adapter"}},
         {"AssociationBackward", std::vector<std::string>{"sfp_transceivers"}},
         {"AssociationEndpoint",
          std::vector<std::string>{"/inv/network_adapter/CX_0"}}});

    auto info = em_config::fetchComponentInfo(configurations, 12);
    ASSERT_TRUE(info.has_value());

    // The 0xFFFF entry describes downstream devices, not an FD component.
    EXPECT_EQ(info->emComponents.size(), 1u);
    EXPECT_FALSE(info->emComponents.contains(0xFFFF));
    EXPECT_FALSE(info->idNameMap.contains(0xFFFF));

    ASSERT_EQ(info->downstreamDevices.size(), 1u);
    ASSERT_TRUE(info->downstreamDevices.contains(1));
    const auto& device = info->downstreamDevices.at(1);
    EXPECT_EQ(device.index, 1);
    EXPECT_EQ(device.name, "Optical_Transceiver_0");
    EXPECT_EQ(device.manufacturerNameSource, "VendorPN");
    ASSERT_EQ(device.associations.size(), 1u);
    EXPECT_EQ(device.associations[0],
              std::make_tuple(std::string("network_adapter"),
                              std::string("sfp_transceivers"),
                              std::string("/inv/network_adapter/CX_0")));
}

TEST_F(EmConfigInternalTest, fetchComponentInfoSkipsDownstreamEntryWithoutIndex)
{
    Configurations configurations;
    configurations.emplace("/em/dev0", makeMctpInfo(12, "CX_0"));

    EmConfigTestDBusHandler::setSubtreeResponse(
        {{devPath, {{"svc", {fwDeviceIntf}}}}});
    EmConfigTestDBusHandler::setProps(
        devPath, fwDeviceIntf, {{"MCTPTargetName", std::string("CX_0")}});

    const std::string base = std::string(fwDeviceIntf) + ".Components";
    EmConfigTestDBusHandler::setProps(
        devPath, base + "0",
        {{"Name", std::string("Optical_Transceiver_0")},
         {"ComponentIdentifier", uint64_t{65535}},
         {"ManufacturerNameSource", std::string("VendorPN")}});

    auto info = em_config::fetchComponentInfo(configurations, 12);
    ASSERT_TRUE(info.has_value());
    EXPECT_TRUE(info->downstreamDevices.empty());
    EXPECT_TRUE(info->emComponents.empty());
}

TEST_F(EmConfigInternalTest, fetchComponentInfoSkipsDownstreamEntryBadIndex)
{
    Configurations configurations;
    configurations.emplace("/em/dev0", makeMctpInfo(12, "CX_0"));

    EmConfigTestDBusHandler::setSubtreeResponse(
        {{devPath, {{"svc", {fwDeviceIntf}}}}});
    EmConfigTestDBusHandler::setProps(
        devPath, fwDeviceIntf, {{"MCTPTargetName", std::string("CX_0")}});

    // An index that does not fit in 16 bits cannot name a device.
    const std::string base = std::string(fwDeviceIntf) + ".Components";
    EmConfigTestDBusHandler::setProps(
        devPath, base + "0",
        {{"Name", std::string("Optical_Transceiver_0")},
         {"ComponentIdentifier", uint64_t{65535}},
         {"DownstreamDeviceIndex", uint64_t{70000}}});

    auto info = em_config::fetchComponentInfo(configurations, 12);
    ASSERT_TRUE(info.has_value());
    EXPECT_TRUE(info->downstreamDevices.empty());
}

TEST_F(EmConfigInternalTest, fetchComponentInfoDownstreamEntrySourceOptional)
{
    Configurations configurations;
    configurations.emplace("/em/dev0", makeMctpInfo(12, "CX_0"));

    EmConfigTestDBusHandler::setSubtreeResponse(
        {{devPath, {{"svc", {fwDeviceIntf}}}}});
    EmConfigTestDBusHandler::setProps(
        devPath, fwDeviceIntf, {{"MCTPTargetName", std::string("CX_0")}});

    // No ManufacturerNameSource, and one of the wrong type: both leave the
    // source unset.
    const std::string base = std::string(fwDeviceIntf) + ".Components";
    EmConfigTestDBusHandler::setProps(
        devPath, base + "0",
        {{"Name", std::string("Optical_Transceiver_0")},
         {"ComponentIdentifier", uint64_t{65535}},
         {"DownstreamDeviceIndex", uint64_t{0}}});
    EmConfigTestDBusHandler::setProps(
        devPath, base + "1",
        {{"Name", std::string("Optical_Transceiver_1")},
         {"ComponentIdentifier", uint64_t{65535}},
         {"DownstreamDeviceIndex", uint64_t{1}},
         {"ManufacturerNameSource", uint64_t{7}}});

    auto info = em_config::fetchComponentInfo(configurations, 12);
    ASSERT_TRUE(info.has_value());
    ASSERT_EQ(info->downstreamDevices.size(), 2u);
    EXPECT_TRUE(info->downstreamDevices.at(0).manufacturerNameSource.empty());
    EXPECT_TRUE(info->downstreamDevices.at(1).manufacturerNameSource.empty());
}

TEST_F(EmConfigInternalTest, downstreamManufacturerSkipsMismatchedDescriptors)
{
    // A descriptor of the wanted type but the other variant, one with another
    // title, and a wrong-sized OUI are passed over for the one that matches.
    const DownstreamDeviceConfig pnConfig{0, "n", {}, "VendorPN"};
    const Descriptors pn{
        {PLDM_FWUP_VENDOR_DEFINED, DescriptorData{'x'}},
        {PLDM_FWUP_VENDOR_DEFINED, VendorDefinedDescriptorInfo{"Other", {'y'}}},
        {PLDM_FWUP_VENDOR_DEFINED, VendorDefinedDescriptorInfo{"VendorPN", {}}},
        {PLDM_FWUP_VENDOR_DEFINED,
         VendorDefinedDescriptorInfo{"VendorPN", {'P', 'N'}}}};
    EXPECT_EQ(em_config::downstreamManufacturer(pnConfig, pn), "PN");

    const DownstreamDeviceConfig ouiConfig{0, "n", {}, "IEEE_OUI"};
    const Descriptors oui{
        {PLDM_FWUP_IEEE_ASSIGNED_COMPANY_ID,
         VendorDefinedDescriptorInfo{"VendorPN", {'A'}}},
        {PLDM_FWUP_IEEE_ASSIGNED_COMPANY_ID, DescriptorData{0x2d, 0xb0}},
        {PLDM_FWUP_IEEE_ASSIGNED_COMPANY_ID, DescriptorData{0x2d, 0xb0, 0x48}}};
    EXPECT_EQ(em_config::downstreamManufacturer(ouiConfig, oui),
              "NVIDIA Corporation");
    EXPECT_EQ(em_config::downstreamManufacturer(
                  ouiConfig,
                  {{PLDM_FWUP_IEEE_ASSIGNED_COMPANY_ID,
                    VendorDefinedDescriptorInfo{"VendorPN", {'A'}}}}),
              std::nullopt);
}

TEST_F(EmConfigInternalTest, downstreamManufacturerFromConfig)
{
    const DownstreamDeviceConfig config{
        0, "Optical_Transceiver_0", {}, "", "Vendor"};
    const Descriptors descriptors{};
    EXPECT_EQ(em_config::downstreamManufacturer(config, descriptors), "Vendor");

    const DownstreamDeviceConfig unset{0, "Optical_Transceiver_0", {}, ""};
    EXPECT_FALSE(
        em_config::downstreamManufacturer(unset, descriptors).has_value());

    const DownstreamDeviceConfig sourced{
        0, "Optical_Transceiver_0", {}, "VendorPN", "Vendor"};
    EXPECT_FALSE(
        em_config::downstreamManufacturer(sourced, descriptors).has_value());
}

TEST_F(EmConfigInternalTest, downstreamManufacturerReadFromConfigEntry)
{
    Configurations configurations;
    configurations.emplace("/em/dev0", makeMctpInfo(12, "CX_0"));

    EmConfigTestDBusHandler::setSubtreeResponse(
        {{devPath, {{"svc", {fwDeviceIntf}}}}});
    EmConfigTestDBusHandler::setProps(
        devPath, fwDeviceIntf, {{"MCTPTargetName", std::string("CX_0")}});

    const std::string base = std::string(fwDeviceIntf) + ".Components";
    EmConfigTestDBusHandler::setProps(
        devPath, base + "0",
        {{"Name", std::string("Optical_Transceiver_0")},
         {"ComponentIdentifier", uint64_t{65535}},
         {"DownstreamDeviceIndex", uint64_t{0}},
         {"Manufacturer", std::string("Vendor")}});

    auto info = em_config::fetchComponentInfo(configurations, 12);
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(info->downstreamDevices.at(0).manufacturer, "Vendor");
}

TEST_F(EmConfigInternalTest, downstreamManufacturerFromVendorPN)
{
    const DownstreamDeviceConfig config{
        0, "Optical_Transceiver_0", {}, "VendorPN"};
    const std::vector<uint8_t> pn{'T', '-', 'R', 'S', '8', 0, 0};
    const Descriptors descriptors{
        {PLDM_FWUP_VENDOR_DEFINED, VendorDefinedDescriptorInfo{"Other", {'x'}}},
        {PLDM_FWUP_VENDOR_DEFINED,
         VendorDefinedDescriptorInfo{"VendorPN", pn}}};

    EXPECT_EQ(em_config::downstreamManufacturer(config, descriptors), "T-RS8");
}

TEST_F(EmConfigInternalTest, downstreamManufacturerFromIeeeOui)
{
    const DownstreamDeviceConfig config{
        0, "Optical_Transceiver_0", {}, "IEEE_OUI"};
    const Descriptors known{
        {PLDM_FWUP_VENDOR_DEFINED,
         VendorDefinedDescriptorInfo{"VendorPN", {'A'}}},
        {PLDM_FWUP_IEEE_ASSIGNED_COMPANY_ID, DescriptorData{0x2d, 0xb0, 0x48}}};
    EXPECT_EQ(em_config::downstreamManufacturer(config, known),
              "NVIDIA Corporation");

    const Descriptors second{
        {PLDM_FWUP_IEEE_ASSIGNED_COMPANY_ID, DescriptorData{0x07, 0x36, 0x34}}};
    EXPECT_EQ(em_config::downstreamManufacturer(config, second),
              "PINEWAVE PTE. LTD.");

    const Descriptors third{
        {PLDM_FWUP_IEEE_ASSIGNED_COMPANY_ID, DescriptorData{0x7e, 0xac, 0xe8}}};
    EXPECT_EQ(em_config::downstreamManufacturer(config, third),
              "TERAHOP PTE.LTD.");
}

TEST_F(EmConfigInternalTest, downstreamManufacturerIeeeOuiUnknownOrAbsent)
{
    const DownstreamDeviceConfig config{0, "n", {}, "IEEE_OUI"};

    // An OUI outside the lookup is reported as upper-case hex, in registry
    // order.
    const Descriptors unknown{
        {PLDM_FWUP_IEEE_ASSIGNED_COMPANY_ID, DescriptorData{0x00, 0xab, 0xcd}}};
    EXPECT_EQ(em_config::downstreamManufacturer(config, unknown), "CDAB00");

    // Descriptor absent, or not 3 bytes.
    EXPECT_EQ(em_config::downstreamManufacturer(config, {}), std::nullopt);
    const Descriptors badSize{
        {PLDM_FWUP_IEEE_ASSIGNED_COMPANY_ID, DescriptorData{0x2d, 0xb0}}};
    EXPECT_EQ(em_config::downstreamManufacturer(config, badSize), std::nullopt);
}

TEST_F(EmConfigInternalTest, downstreamManufacturerUnavailable)
{
    const Descriptors withPn{{PLDM_FWUP_VENDOR_DEFINED,
                              VendorDefinedDescriptorInfo{"VendorPN", {'A'}}}};

    // Source not configured or unsupported.
    EXPECT_EQ(em_config::downstreamManufacturer({0, "n", {}, ""}, withPn),
              std::nullopt);
    EXPECT_EQ(em_config::downstreamManufacturer({0, "n", {}, "Other"}, withPn),
              std::nullopt);
    // Descriptor absent or empty.
    EXPECT_EQ(em_config::downstreamManufacturer({0, "n", {}, "VendorPN"}, {}),
              std::nullopt);
    const Descriptors emptyPn{{PLDM_FWUP_VENDOR_DEFINED,
                               VendorDefinedDescriptorInfo{"VendorPN", {0}}}};
    EXPECT_EQ(
        em_config::downstreamManufacturer({0, "n", {}, "VendorPN"}, emptyPn),
        std::nullopt);
}

TEST_F(EmConfigInternalTest, fetchExcludedInventorySubtreeThrowIsEmpty)
{
    // Platforms needing no opt-out publish no exclusion config at all, which
    // surfaces as a GetSubTree error: nothing is excluded.
    EmConfigTestDBusHandler::setThrowGetSubtree(true);
    EXPECT_TRUE(em_config::fetchExcludedInventory()->empty());
}

TEST_F(EmConfigInternalTest, fetchExcludedInventoryUnreachableIsNotAnAnswer)
{
    // An empty answer while entity-manager cannot be read is not "nothing
    // excluded": the caller must not keep it.
    EmConfigTestDBusHandler::setReachable(false);
    EXPECT_FALSE(em_config::fetchExcludedInventory().has_value());
}

TEST_F(EmConfigInternalTest, fetchExcludedInventoryNoConfigIsEmpty)
{
    EXPECT_TRUE(em_config::fetchExcludedInventory()->empty());
}

TEST_F(EmConfigInternalTest, fetchExcludedInventoryUnionsAcrossObjects)
{
    // Entry 0: empty service map — skipped.
    // Entry 1: props read throws (no canned props) — skipped.
    // Entry 2: interface present but no ExcludedInventory property —
    //          skipped.
    // Entries 3/4: contribute, and are unioned (with an overlap).
    EmConfigTestDBusHandler::setSubtreeResponse({
        {"/em/excl_empty", {}},
        {"/em/excl_throws", {{"svc", {em_config::pldmExclusionIntf}}}},
        {"/em/excl_noprop", {{"svc", {em_config::pldmExclusionIntf}}}},
        {"/em/excl_a", {{"svc", {em_config::pldmExclusionIntf}}}},
        {"/em/excl_b", {{"svc", {em_config::pldmExclusionIntf}}}},
    });
    EmConfigTestDBusHandler::setProps("/em/excl_noprop",
                                      em_config::pldmExclusionIntf,
                                      {{"Type", std::string("PLDMExcl")}});
    EmConfigTestDBusHandler::setProps(
        "/em/excl_a", em_config::pldmExclusionIntf,
        {{"ExcludedInventory",
          std::vector<std::string>{"/inv/dev56", "/inv/dev57"}}});
    EmConfigTestDBusHandler::setProps(
        "/em/excl_b", em_config::pldmExclusionIntf,
        {{"ExcludedInventory",
          std::vector<std::string>{"/inv/dev57", "/inv/dev58"}}});

    EXPECT_EQ(
        *em_config::fetchExcludedInventory(),
        ExcludedInventoryPaths({"/inv/dev56", "/inv/dev57", "/inv/dev58"}));
}

TEST_F(EmConfigInternalTest, fetchExcludedInventoryRejectsUnusableEntries)
{
    // An empty path string and a non-array property value must be dropped
    // rather than accepted verbatim: a usable neighbour in the same array
    // still lands.
    EmConfigTestDBusHandler::setSubtreeResponse({
        {"/em/strs", {{"svc", {em_config::pldmExclusionIntf}}}},
        {"/em/scalar", {{"svc", {em_config::pldmExclusionIntf}}}},
    });
    EmConfigTestDBusHandler::setProps(
        "/em/strs", em_config::pldmExclusionIntf,
        {{"ExcludedInventory", std::vector<std::string>{"", "/inv/dev57"}}});
    // Not an array at all — reported and ignored.
    EmConfigTestDBusHandler::setProps(
        "/em/scalar", em_config::pldmExclusionIntf,
        {{"ExcludedInventory", std::string("/inv/dev58")}});

    EXPECT_EQ(*em_config::fetchExcludedInventory(),
              ExcludedInventoryPaths({"/inv/dev57"}));
}

constexpr auto endpointPath =
    "/au/com/codeconstruct/mctp1/networks/1/endpoints/56";

using AssociationList =
    std::vector<std::tuple<std::string, std::string, std::string>>;

TEST_F(EmConfigInternalTest, fetchConfiguredByPathReadsTheForwardAssociation)
{
    EmConfigTestDBusHandler::setProperty(
        endpointPath, em_config::associationDefinitionsIntf, "Associations",
        AssociationList{{"configured_by", "configures", "/inv/dev56"},
                        {"some_other", "reverse", "/inv/other"}});

    EXPECT_EQ(em_config::fetchConfiguredByPath(56, 1),
              std::optional<std::string>("/inv/dev56"));
}

TEST_F(EmConfigInternalTest, fetchConfiguredByPathUnpublishedReturnsNullopt)
{
    // No Association.Definitions at all — the common case for an endpoint
    // mctpreactor has not (yet, or ever) named, modeled by the mock throwing
    // on an unregistered key.
    EXPECT_EQ(em_config::fetchConfiguredByPath(99, 1), std::nullopt);
}

TEST_F(EmConfigInternalTest,
       fetchConfiguredByPathNoConfiguredByEntryReturnsNullopt)
{
    EmConfigTestDBusHandler::setProperty(
        endpointPath, em_config::associationDefinitionsIntf, "Associations",
        AssociationList{{"some_other", "reverse", "/inv/other"}});

    EXPECT_EQ(em_config::fetchConfiguredByPath(56, 1), std::nullopt);
}

TEST_F(EmConfigInternalTest, fetchConfiguredByPathWrongTypeReturnsNullopt)
{
    EmConfigTestDBusHandler::setProperty(
        endpointPath, em_config::associationDefinitionsIntf, "Associations",
        std::string("not-an-association-list"));

    EXPECT_EQ(em_config::fetchConfiguredByPath(56, 1), std::nullopt);
}

TEST_F(EmConfigInternalTest, isExcludedInventoryMatchesConfiguredByTarget)
{
    EmConfigTestDBusHandler::setProperty(
        endpointPath, em_config::associationDefinitionsIntf, "Associations",
        AssociationList{{"configured_by", "configures", "/inv/dev56"}});

    const ExcludedInventoryPaths excluded{"/inv/dev56", "/inv/other"};
    EXPECT_TRUE(em_config::isExcludedInventory(excluded, 56, 1));

    const ExcludedInventoryPaths notExcluded{"/inv/other"};
    EXPECT_FALSE(em_config::isExcludedInventory(notExcluded, 56, 1));
}

TEST_F(EmConfigInternalTest, isExcludedInventoryMatchesBareDeviceName)
{
    EmConfigTestDBusHandler::setProperty(
        endpointPath, em_config::associationDefinitionsIntf, "Associations",
        AssociationList{
            {"configured_by", "configures", "/inv/chassis/BlueField_0/BF4_0"}});

    const ExcludedInventoryPaths byName{"BF4_0"};
    EXPECT_TRUE(em_config::isExcludedInventory(byName, 56, 1));

    const ExcludedInventoryPaths otherName{"BF4_1", "BlueField_0"};
    EXPECT_FALSE(em_config::isExcludedInventory(otherName, 56, 1));
}

TEST_F(EmConfigInternalTest, isExcludedPathMatchesPathOrLastSegment)
{
    const ExcludedInventoryPaths excluded{"/inv/dev56", "BF4_0"};
    EXPECT_TRUE(em_config::isExcludedPath(excluded, "/inv/dev56"));
    EXPECT_TRUE(em_config::isExcludedPath(excluded, "/inv/chassis/BF4_0"));
    EXPECT_FALSE(em_config::isExcludedPath(excluded, "/inv/chassis/BF4_1"));
    EXPECT_FALSE(em_config::isExcludedPath({}, "/inv/dev56"));
}

TEST_F(EmConfigInternalTest,
       isExcludedInventoryReadsNothingWhenNothingIsExcluded)
{
    // the mock throws on a key it has not got, which reads as unresolved
    // too: so, to tell a read from none, serve one that would exclude
    EmConfigTestDBusHandler::setProperty(
        endpointPath, em_config::associationDefinitionsIntf, "Associations",
        AssociationList{{"configured_by", "configures", "/inv/dev56"}});
    EXPECT_FALSE(em_config::isExcludedInventory({}, 56, 1));
}

TEST_F(EmConfigInternalTest,
       isExcludedInventoryUnresolvedEndpointIsNeverExcluded)
{
    // No configured_by association at all — nothing to match against, so
    // this must not be treated as conservatively excluded.
    const ExcludedInventoryPaths excluded{"/inv/dev99"};
    EXPECT_FALSE(em_config::isExcludedInventory(excluded, 99, 1));
}

TEST_F(EmConfigInternalTest, expectedComponentIdsGroupsByNameAndSkipsEmpty)
{
    // Pre-update validation coverage obligations: every EM-declared
    // component with a Name is expected; identifiers sharing a Name group
    // into one alternative set (any one packaged id covers the name).
    const Associations updatable{
        {"inventory", "activation", "/xyz/openbmc_project/inventory/gpu0"}};
    const CreateComponentIdNameMap emComponents{
        {1, {"GPU_FW", updatable, "NVIDIA", false}},
        {2, {"GPU_FW", updatable, "NVIDIA", false}},
        {3, {"CPLD_FW", {}, "NVIDIA", false}},
        {4, {"", updatable, "NVIDIA", false}}};

    EXPECT_EQ(
        em_config::expectedComponentIds(emComponents),
        (ExpectedComponentIdsByName{{"GPU_FW", {1, 2}}, {"CPLD_FW", {3}}}));
    EXPECT_TRUE(em_config::expectedComponentIds({}).empty());
}

TEST_F(EmConfigInternalTest, expectedComponentIdsSkipsInventoryOnlyComponents)
{
    // An InfoROM-style component carries only the "active" association: it
    // is reported, never updated, and no package carries an image for it,
    // so it must not become a coverage obligation.
    const std::string gpu = "/xyz/openbmc_project/inventory/gpu0";
    const CreateComponentIdNameMap emComponents{
        {49152,
         {"HGX_FW_GPU_0", {{"inventory", "activation", gpu}}, "NVIDIA", false}},
        {49168,
         {"HGX_InfoROM_GPU_0",
          {{"inventory", "active", gpu}},
          "NVIDIA",
          false}}};

    EXPECT_EQ(em_config::expectedComponentIds(emComponents),
              (ExpectedComponentIdsByName{{"HGX_FW_GPU_0", {49152}}}));
}

TEST_F(EmConfigInternalTest,
       isFirmwareInventoryOnlyComponentNeedsActivationAbsent)
{
    const std::string inv = "/xyz/openbmc_project/inventory/dev";
    EXPECT_TRUE(em_config::isFirmwareInventoryOnlyComponent(
        {{"inventory", "active", inv}}));
    EXPECT_FALSE(em_config::isFirmwareInventoryOnlyComponent(
        {{"inventory", "activation", inv}}));
    EXPECT_FALSE(em_config::isFirmwareInventoryOnlyComponent(
        {{"inventory", "active", inv}, {"inventory", "activation", inv}}));
    // No associations declared (e.g. an UpdateOnly BMC component): not
    // classified inventory-only, so it stays a coverage obligation.
    EXPECT_FALSE(em_config::isFirmwareInventoryOnlyComponent({}));
}

TEST_F(EmConfigInternalTest, expectedComponentIdsDerivedFromFetchedEmComponents)
{
    Configurations configurations;
    configurations.emplace("/em/dev0", makeMctpInfo(12, "ERoT_GPU_0"));

    EmConfigTestDBusHandler::setSubtreeResponse(
        {{devPath, {{"svc", {fwDeviceIntf}}}}});
    EmConfigTestDBusHandler::setProps(
        devPath, fwDeviceIntf, {{"MCTPTargetName", std::string("ERoT_GPU_0")}});

    const std::string base = std::string(fwDeviceIntf) + ".Components";
    EmConfigTestDBusHandler::setProps(
        devPath, base + "0",
        {{"Name", std::string("GPU_FW")},
         {"ComponentIdentifier", uint16_t{1}},
         {"AssociationForward", std::vector<std::string>{"inventory"}},
         {"AssociationBackward", std::vector<std::string>{"activation"}},
         {"AssociationEndpoint", std::vector<std::string>{"/inv/gpu0"}}});
    // UpdateOnly concerns Software.Version object ownership, not
    // updatability: the component stays a coverage obligation.
    EmConfigTestDBusHandler::setProps(devPath, base + "1",
                                      {{"Name", std::string("BMC_FW")},
                                       {"ComponentIdentifier", uint16_t{16}},
                                       {"UpdateOnly", true}});
    // Inventory-only (InfoROM-style): only the "active" association.
    EmConfigTestDBusHandler::setProps(
        devPath, base + "2",
        {{"Name", std::string("InfoROM")},
         {"ComponentIdentifier", uint16_t{17}},
         {"AssociationForward", std::vector<std::string>{"inventory"}},
         {"AssociationBackward", std::vector<std::string>{"active"}},
         {"AssociationEndpoint", std::vector<std::string>{"/inv/gpu0"}}});

    auto info = em_config::fetchComponentInfo(configurations, 12);
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(em_config::expectedComponentIds(info->emComponents),
              (ExpectedComponentIdsByName{{"GPU_FW", {1}}, {"BMC_FW", {16}}}));
}

TEST_F(EmConfigInternalTest, configuredFirmwareTargetsListsUpdatableDevices)
{
    // Read straight from the PLDMFirmwareDevice configuration, so a device
    // with no discovered endpoint (e.g. a GPU that left MCTP) is listed. A
    // device whose components are all inventory-only is not an update
    // target; entries without a usable MCTPTargetName are skipped.
    EmConfigTestDBusHandler::setSubtreeResponse(
        {{"/em/gpu0", {{"svc", {fwDeviceIntf}}}},
         {"/em/inforom", {{"svc", {fwDeviceIntf}}}},
         {"/em/noname", {{"svc", {fwDeviceIntf}}}},
         {"/em/throws", {{"svc", {fwDeviceIntf}}}}});

    const std::string base = std::string(fwDeviceIntf) + ".Components";
    EmConfigTestDBusHandler::setProps(
        "/em/gpu0", fwDeviceIntf,
        {{"MCTPTargetName", std::string("HGX_GPU_0")}});
    EmConfigTestDBusHandler::setProps(
        "/em/gpu0", base + "0",
        {{"Name", std::string("HGX_FW_GPU_0")},
         {"ComponentIdentifier", uint16_t{49152}},
         {"AssociationForward", std::vector<std::string>{"inventory"}},
         {"AssociationBackward", std::vector<std::string>{"activation"}},
         {"AssociationEndpoint", std::vector<std::string>{"/inv/gpu0"}}});

    EmConfigTestDBusHandler::setProps(
        "/em/inforom", fwDeviceIntf,
        {{"MCTPTargetName", std::string("INFOROM_ONLY")}});
    EmConfigTestDBusHandler::setProps(
        "/em/inforom", base + "0",
        {{"Name", std::string("HGX_InfoROM_GPU_0")},
         {"ComponentIdentifier", uint16_t{49168}},
         {"AssociationForward", std::vector<std::string>{"inventory"}},
         {"AssociationBackward", std::vector<std::string>{"active"}},
         {"AssociationEndpoint", std::vector<std::string>{"/inv/gpu0"}}});

    EmConfigTestDBusHandler::setProps("/em/noname", fwDeviceIntf, {});

    EXPECT_EQ(em_config::fetchConfiguredFirmwareTargets(),
              (std::set<std::string>{"HGX_GPU_0"}));
}

TEST_F(EmConfigInternalTest, configuredFirmwareTargetsEmptyWhenSubtreeFails)
{
    EmConfigTestDBusHandler::setThrowGetSubtree(true);
    EXPECT_TRUE(em_config::fetchConfiguredFirmwareTargets().empty());
}

TEST_F(EmConfigInternalTest, staticEidTargetNamesKeyedByStaticEndpointId)
{
    // Only transport configurations carrying both a StaticEndpointID and a
    // Name are listed; unreadable entries are skipped.
    constexpr auto usbIntf = "xyz.openbmc_project.Configuration.MCTPUSBDevice";
    EmConfigTestDBusHandler::setSubtreeResponse(
        {{"/em/cpu0", {{"svc", {usbIntf}}}},
         {"/em/pool", {{"svc", {usbIntf}}}},
         {"/em/throws", {{"svc", {usbIntf}}}}});
    EmConfigTestDBusHandler::setProps(
        "/em/cpu0", usbIntf,
        {{"Name", std::string("HGX_CPU_0")},
         {"StaticEndpointID", std::string("14")}});
    // A bridge-pool-only entry has no StaticEndpointID.
    EmConfigTestDBusHandler::setProps("/em/pool", usbIntf,
                                      {{"Name", std::string("HGX_GPU_0")}});

    const auto names = em_config::fetchStaticEidTargetNames();
    EXPECT_EQ(names, (std::map<pldm::eid, std::set<std::string>>{
                         {14, {"HGX_CPU_0"}}}));
}

// Devices of the platform topology: an NvDevice with a .Transport child and
// a PLDMDevice record "<device>_PLDM". The fake serves one subtree for every
// interface, so each reader finds its own records by the interface it reads.
constexpr auto nvDeviceIntf = "xyz.openbmc_project.Configuration.NvDevice";
constexpr auto pldmDeviceIntf = "xyz.openbmc_project.Configuration.PLDMDevice";

class EmConfigTopologyTest : public EmConfigInternalTest
{
  protected:
    void addObject(const std::string& path)
    {
        subtree.emplace_back(
            path, std::vector<std::pair<std::string, std::vector<std::string>>>{
                      {"svc", {}}});
        EmConfigTestDBusHandler::setSubtreeResponse(subtree);
    }

    void addDevice(const std::string& name, const std::string& kind,
                   std::optional<uint64_t> eid, const std::string& medium)
    {
        const std::string path = "/em/topo/" + name;
        addObject(path);
        pldm::utils::PropertyMap props{{"Name", name}, {"Kind", kind}};
        if (eid)
        {
            props.emplace("EID", *eid);
        }
        EmConfigTestDBusHandler::setProps(path, nvDeviceIntf, props);
        if (!medium.empty())
        {
            EmConfigTestDBusHandler::setProps(
                path, std::string(nvDeviceIntf) + ".Transport",
                {{"Medium", medium}});
        }
    }

    void addRecord(const std::string& recordName,
                   const pldm::utils::PropertyMap& updateable,
                   const pldm::utils::PropertyMap& inventoryOnly = {})
    {
        const std::string path = "/em/rec/" + recordName;
        addObject(path);
        EmConfigTestDBusHandler::setProps(path, pldmDeviceIntf,
                                          {{"Name", recordName}});
        const std::string base(pldmDeviceIntf);
        EmConfigTestDBusHandler::setProps(path, base + ".UpdateableComponents",
                                          updateable);
        EmConfigTestDBusHandler::setProps(
            path, base + ".FWInventoryOnlyComponent", inventoryOnly);
    }

    void addPrefix(const std::string& prefix)
    {
        addObject("/em/a/prefix");
        EmConfigTestDBusHandler::setProps(
            "/em/a/prefix", "xyz.openbmc_project.Configuration.DevicePrefix",
            {{"Prefix", prefix}});
    }

    pldm::utils::GetSubTreeResponse subtree;
};

TEST_F(EmConfigTopologyTest, fetchComponentInfoUnpacksTheDeviceRecord)
{
    // A device without a PLDMFirmwareDevice entry takes its components from
    // its PLDMDevice record, associated by the device kind.
    addPrefix("HGX_");
    addDevice("HGX_GPU_0", "gpu", 20, "usb");
    addRecord("HGX_GPU_0_PLDM",
              {{"HGX_FW_GPU_0", uint64_t{49152}},
               {"HGX_FW_BMC_0", uint64_t{16}}},
              {{"HGX_InfoROM_GPU_0", uint64_t{49168}}});
    Configurations configurations;
    configurations.emplace("/em/gpu", makeMctpInfo(20, "HGX_GPU_0"));

    auto info = em_config::fetchComponentInfo(configurations, 20);
    ASSERT_TRUE(info.has_value());
    ASSERT_EQ(3U, info->emComponents.size());
    EXPECT_EQ((ComponentIdNameMap{{49152, "HGX_FW_GPU_0"},
                                  {16, "HGX_FW_BMC_0"},
                                  {49168, "HGX_InfoROM_GPU_0"}}),
              info->idNameMap);
    EXPECT_TRUE(info->downstreamDevices.empty());

    const std::string chassis =
        "/xyz/openbmc_project/inventory/system/chassis/HGX_GPU_0";
    EXPECT_EQ((ComponentObject{"HGX_FW_GPU_0",
                               {{"inventory", "activation", chassis}},
                               "NVIDIA",
                               false}),
              info->emComponents.at(49152));
    EXPECT_EQ((ComponentObject{"HGX_InfoROM_GPU_0",
                               {{"inventory", "active", chassis}},
                               "NVIDIA",
                               false}),
              info->emComponents.at(49168));
    // The BMC firmware behind an ERoT is updated, never inventoried.
    EXPECT_EQ((ComponentObject{"HGX_FW_BMC_0", {}, "NVIDIA", true}),
              info->emComponents.at(16));
}

TEST_F(EmConfigTopologyTest, fetchComponentInfoUnpacksTheDownstreamDevices)
{
    // The optical transceiver of a CX9 IO board is a downstream device of
    // its record, plugged into the ports of the device.
    addDevice("CX_1", "cx9_io", 63, "bridge");
    addRecord("CX_1_PLDM", {{"FW_CX_1", uint64_t{1}}});
    const std::string base(pldmDeviceIntf);
    const std::string recordPath = "/em/rec/CX_1_PLDM";
    EmConfigTestDBusHandler::setProps(
        recordPath, pldmDeviceIntf,
        {{"Name", std::string("CX_1_PLDM")},
         {"NetworkAdapter", std::string("NIC_0")}});
    EmConfigTestDBusHandler::setProps(recordPath, base + ".DownstreamDevices",
                                      {{"Optical_Transceiver_1", uint64_t{1}}});
    EmConfigTestDBusHandler::setProps(
        recordPath, base + ".Ports",
        {{"200", std::string("C4_1")}, {"201", std::string("C3_2")}});
    Configurations configurations;
    configurations.emplace("/em/cx", makeMctpInfo(63, "CX_1"));

    auto info = em_config::fetchComponentInfo(configurations, 63);
    ASSERT_TRUE(info.has_value());
    ASSERT_EQ(1U, info->downstreamDevices.size());
    const auto& device = info->downstreamDevices.at(1);
    EXPECT_EQ(1, device.index);
    EXPECT_EQ("Optical_Transceiver_1", device.name);
    EXPECT_EQ("IEEE_OUI", device.manufacturerNameSource);
    const std::string ports =
        "/xyz/openbmc_project/inventory/system/chassis/CX_1/NetworkAdapters/"
        "NIC_0/Ports/";
    EXPECT_EQ((Associations{{"inventory", "activation", ports + "C4_1"},
                            {"inventory", "activation", ports + "C3_2"}}),
              device.associations);
    // the transceiver is not a component of the device itself
    EXPECT_EQ(1U, info->emComponents.size());
}

TEST_F(EmConfigTopologyTest, fetchComponentInfoNeedsTheRecordAndTheDevice)
{
    // A record of a device the topology does not describe, a device whose
    // record lists no component, and a device without a record have no
    // component info.
    addRecord("HGX_GPU_1_PLDM", {{"HGX_FW_GPU_1", uint64_t{49152}}});
    addDevice("HGX_GPU_2", "gpu", 22, "usb");
    addRecord("HGX_GPU_2_PLDM", {});
    addDevice("HGX_GPU_3", "gpu", 23, "usb");
    Configurations configurations;
    configurations.emplace("/em/gpu1", makeMctpInfo(21, "HGX_GPU_1"));
    configurations.emplace("/em/gpu2", makeMctpInfo(22, "HGX_GPU_2"));
    configurations.emplace("/em/gpu3", makeMctpInfo(23, "HGX_GPU_3"));

    EXPECT_FALSE(em_config::fetchComponentInfo(configurations, 21));
    EXPECT_FALSE(em_config::fetchComponentInfo(configurations, 22));
    EXPECT_FALSE(em_config::fetchComponentInfo(configurations, 23));
}

TEST_F(EmConfigTopologyTest, fetchComponentInfoPrefersThePldmFirmwareDevice)
{
    // A device with both a PLDMFirmwareDevice entry and a topology record
    // takes its components from the entry only.
    addDevice("HGX_GPU_0", "gpu", 20, "usb");
    addRecord("HGX_GPU_0_PLDM", {{"HGX_FW_GPU_0", uint64_t{49152}}});
    addObject(devPath);
    EmConfigTestDBusHandler::setProps(
        devPath, fwDeviceIntf, {{"MCTPTargetName", std::string("HGX_GPU_0")}});
    EmConfigTestDBusHandler::setProps(
        devPath, std::string(fwDeviceIntf) + ".Components0",
        {{"Name", std::string("ENTRY_FW")},
         {"ComponentIdentifier", uint16_t{1}},
         {"AssociationForward", std::vector<std::string>{"inventory"}},
         {"AssociationBackward", std::vector<std::string>{"activation"}},
         {"AssociationEndpoint", std::vector<std::string>{"/inv/entry"}}});
    Configurations configurations;
    configurations.emplace("/em/gpu", makeMctpInfo(20, "HGX_GPU_0"));

    auto info = em_config::fetchComponentInfo(configurations, 20);
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ((ComponentIdNameMap{{1, "ENTRY_FW"}}), info->idNameMap);
    EXPECT_EQ((ComponentObject{"ENTRY_FW",
                               {{"inventory", "activation", "/inv/entry"}},
                               "NVIDIA",
                               false}),
              info->emComponents.at(1));
}

TEST_F(EmConfigTopologyTest, configuredFirmwareTargetsListsRecordDevices)
{
    // A device with a record that has an updatable component is a target,
    // update-only ones included; one whose components are all
    // inventory-only is not, nor is a record without a device.
    addDevice("HGX_GPU_0", "gpu", 20, "usb");
    addRecord("HGX_GPU_0_PLDM", {{"HGX_FW_GPU_0", uint64_t{49152}}});
    addDevice("HGX_GPU_1", "gpu", 21, "usb");
    addRecord("HGX_GPU_1_PLDM", {}, {{"HGX_InfoROM_GPU_1", uint64_t{49168}}});
    addDevice("HGX_ERoT_BMC_0", "erot", 22, "spi");
    addRecord("HGX_ERoT_BMC_0_PLDM", {{"HGX_FW_BMC_0", uint64_t{16}}});
    addRecord("HGX_GPU_4_PLDM", {{"HGX_FW_GPU_4", uint64_t{49152}}});

    EXPECT_EQ((std::set<std::string>{"HGX_ERoT_BMC_0", "HGX_GPU_0"}),
              em_config::fetchConfiguredFirmwareTargets());
}

TEST_F(EmConfigTopologyTest, staticEidTargetNamesListTopologyDevices)
{
    // A topology device is listed under its EID when it has a medium other
    // than a bridge: the bridge's EID is the downstream pool's way in.
    addDevice("HGX_GPU_0", "gpu", 20, "usb");
    addDevice("HGX_ERoT_GPU_0", "erot", 20, "i2c");
    addDevice("HGX_FPGA_0", "fpga", 21, "bridge");
    addDevice("HGX_GPU_1", "gpu", 22, "");
    addDevice("HGX_GPU_2", "gpu", std::nullopt, "usb");

    EXPECT_EQ((std::map<pldm::eid, std::set<std::string>>{
                  {20, {"HGX_GPU_0", "HGX_ERoT_GPU_0"}}}),
              em_config::fetchStaticEidTargetNames());
}

} // namespace
