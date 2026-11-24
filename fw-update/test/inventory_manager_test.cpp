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

#include "common/utils.hpp"
#include "fw-update/inventory_manager.hpp"
#include "requester/test/mock_request.hpp"
#include "test/test_instance_id.hpp"

#include <libpldm/firmware_update.h>

#include <gtest/gtest.h>

using namespace pldm;
using namespace std::chrono;
using namespace pldm::fw_update;

class InventoryManagerTest : public testing::Test
{
  protected:
    InventoryManagerTest() :
        event(sdeventplus::Event::get_default()), instanceIdDb(),
        reqHandler(nullptr, event, instanceIdDb, false, seconds(1), 2,
                   milliseconds(100)),
        inventoryManager(&dBusHandler, reqHandler, instanceIdDb, nullptr,
                         nullptr, nullptr, outDescriptorMap,
                         outDownstreamDescriptorMap, outComponentInfoMap,
                         outDownstreamComponentInfoMap)
    {}

    int fd = -1;
    const pldm::utils::DBusHandler dBusHandler;
    sdeventplus::Event event;
    TestInstanceIdDb instanceIdDb;
    requester::Handler<requester::Request> reqHandler;
    DescriptorMap outDescriptorMap{};
    DownstreamDescriptorMap outDownstreamDescriptorMap{};
    ComponentInfoMap outComponentInfoMap{};
    DownstreamComponentInfoMap outDownstreamComponentInfoMap{};
    InventoryManager inventoryManager;
    std::string messageError;
    std::string resolution;
};

TEST_F(InventoryManagerTest, handleQueryDeviceIdentifiersResponse)
{
    constexpr size_t respPayloadLength1 = 49;
    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) + respPayloadLength1>
        queryDeviceIdentifiersResp1{
            0x00, 0x00, 0x00, 0x00, 0x2b, 0x00, 0x00, 0x00, 0x03, 0x01, 0x00,
            0x04, 0x00, 0x0a, 0x0b, 0x0c, 0x0d, 0x02, 0x00, 0x10, 0x00, 0x12,
            0x44, 0xd2, 0x64, 0x8d, 0x7d, 0x47, 0x18, 0xa0, 0x30, 0xfc, 0x8a,
            0x56, 0x58, 0x7d, 0x5b, 0xFF, 0xFF, 0x0B, 0x00, 0x01, 0x07, 0x4f,
            0x70, 0x65, 0x6e, 0x42, 0x4d, 0x43, 0x01, 0x02};
    auto responseMsg1 =
        reinterpret_cast<const pldm_msg*>(queryDeviceIdentifiersResp1.data());
    [[maybe_unused]] auto co1 =
        inventoryManager.parseQueryDeviceIdentifiersResponse(
            1, responseMsg1, respPayloadLength1, messageError, resolution);
    stdexec::sync_wait(std::move(co1));

    DescriptorMap descriptorMap1{
        {0x01,
         {{PLDM_FWUP_IANA_ENTERPRISE_ID,
           std::vector<uint8_t>{0x0a, 0x0b, 0x0c, 0xd}},
          {PLDM_FWUP_UUID,
           std::vector<uint8_t>{0x12, 0x44, 0xd2, 0x64, 0x8d, 0x7d, 0x47, 0x18,
                                0xa0, 0x30, 0xfc, 0x8a, 0x56, 0x58, 0x7d,
                                0x5b}},
          {PLDM_FWUP_VENDOR_DEFINED,
           std::make_tuple("OpenBMC", std::vector<uint8_t>{0x01, 0x02})}}}};

    EXPECT_EQ(outDescriptorMap.size(), descriptorMap1.size());
    EXPECT_EQ(outDescriptorMap, descriptorMap1);

    constexpr size_t respPayloadLength2 = 26;
    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) + respPayloadLength2>
        queryDeviceIdentifiersResp2{
            0x00, 0x00, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00, 0x01, 0x02,
            0x00, 0x10, 0x00, 0xF0, 0x18, 0x87, 0x8C, 0xCB, 0x7D, 0x49,
            0x43, 0x98, 0x00, 0xA0, 0x2F, 0x59, 0x9A, 0xCA, 0x02};
    auto responseMsg2 =
        reinterpret_cast<const pldm_msg*>(queryDeviceIdentifiersResp2.data());
    [[maybe_unused]] auto co2 =
        inventoryManager.parseQueryDeviceIdentifiersResponse(
            2, responseMsg2, respPayloadLength2, messageError, resolution);
    stdexec::sync_wait(std::move(co2));
    DescriptorMap descriptorMap2{
        {0x01,
         {{PLDM_FWUP_IANA_ENTERPRISE_ID,
           std::vector<uint8_t>{0x0a, 0x0b, 0x0c, 0xd}},
          {PLDM_FWUP_UUID,
           std::vector<uint8_t>{0x12, 0x44, 0xd2, 0x64, 0x8d, 0x7d, 0x47, 0x18,
                                0xa0, 0x30, 0xfc, 0x8a, 0x56, 0x58, 0x7d,
                                0x5b}},
          {PLDM_FWUP_VENDOR_DEFINED,
           std::make_tuple("OpenBMC", std::vector<uint8_t>{0x01, 0x02})}}},
        {0x02,
         {{PLDM_FWUP_UUID,
           std::vector<uint8_t>{0xF0, 0x18, 0x87, 0x8C, 0xCB, 0x7D, 0x49, 0x43,
                                0x98, 0x00, 0xA0, 0x2F, 0x59, 0x9A, 0xCA,
                                0x02}}}}};
    EXPECT_EQ(outDescriptorMap.size(), descriptorMap2.size());
    EXPECT_EQ(outDescriptorMap, descriptorMap2);
}

TEST_F(InventoryManagerTest, handleQueryDeviceIdentifiersResponseErrorCC)
{
    constexpr size_t respPayloadLength = 1;
    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) + respPayloadLength>
        queryDeviceIdentifiersResp{0x00, 0x00, 0x00, 0x01};
    auto responseMsg =
        reinterpret_cast<const pldm_msg*>(queryDeviceIdentifiersResp.data());
    [[maybe_unused]] auto co =
        inventoryManager.parseQueryDeviceIdentifiersResponse(
            1, responseMsg, respPayloadLength, messageError, resolution);
    EXPECT_EQ(outDescriptorMap.size(), 0);
}

// Disabled due to timeout after commit "requester: Cleanup request after a
// failed send" The test uses PLDM_START_AND_END transfer flag which triggers a
// call to getDownstreamFirmwareParameters. With null transport in the test
// environment, this send fails and now calls responseHandler(eid, nullptr, 0)
// per the commit. Without an event loop running (no waitEventExpiry call), the
// coroutine hangs waiting for a response that will never arrive.
TEST_F(InventoryManagerTest, DISABLED_handleQueryDownstreamIdentifierResponse)
{
    constexpr uint8_t eid = 1;
    constexpr uint8_t downstreamDeviceCount = 1;
    constexpr uint32_t downstreamDeviceLen = 11;
    constexpr size_t respPayloadLength =
        PLDM_QUERY_DOWNSTREAM_IDENTIFIERS_RESP_MIN_LEN + downstreamDeviceLen;

    std::array<uint8_t, sizeof(pldm_msg_hdr) + respPayloadLength>
        queryDownstreamIdentifiersResp{
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05,
            0x0B, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
            0x01, 0x00, 0x04, 0x00, 0x00, 0x00, 0xa0, 0x15};
    auto responseMsg = new (queryDownstreamIdentifiersResp.data()) pldm_msg;

    [[maybe_unused]] auto co =
        inventoryManager.parseQueryDownstreamIdentifiersResponse(
            eid, responseMsg, respPayloadLength);
    stdexec::sync_wait(std::move(co));

    DownstreamDeviceInfo downstreamDevices = {
        {0,
         {{PLDM_FWUP_IANA_ENTERPRISE_ID,
           std::vector<uint8_t>{0x00, 0x00, 0xa0, 0x15}}}}};
    DownstreamDescriptorMap refDownstreamDescriptorMap{
        {eid, downstreamDevices}};

    ASSERT_EQ(outDownstreamDescriptorMap.size(), downstreamDeviceCount);
    ASSERT_EQ(outDownstreamDescriptorMap.size(),
              refDownstreamDescriptorMap.size());
    ASSERT_EQ(outDownstreamDescriptorMap, refDownstreamDescriptorMap);
}

TEST_F(InventoryManagerTest, handleQueryDownstreamIdentifierResponseErrorCC)
{
    constexpr size_t respPayloadLength = 1;
    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) + respPayloadLength>
        queryDownstreamIdentifiersResp{0x00, 0x00, 0x00, 0x01};
    const auto responseMsg =
        new (const_cast<unsigned char*>(queryDownstreamIdentifiersResp.data()))
            pldm_msg;
    [[maybe_unused]] auto co =
        inventoryManager.parseQueryDownstreamIdentifiersResponse(
            1, responseMsg, respPayloadLength);
    stdexec::sync_wait(std::move(co));

    ASSERT_EQ(outDownstreamDescriptorMap.size(), 0);
}

// DSP0267 Table 14: QueryDownstreamDevices is optional, and a device that
// proxies nothing answers ERROR_UNSUPPORTED_PLDM_CMD. That must be treated
// as "no downstream devices" rather than retried or logged as a failure.
TEST_F(InventoryManagerTest, handleQueryDownstreamDevicesResponseUnsupportedCmd)
{
    constexpr size_t respPayloadLength = 10;
    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) + respPayloadLength>
        queryDownstreamDevicesResp{0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00,
                                   0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    const auto responseMsg = new (
        const_cast<unsigned char*>(queryDownstreamDevicesResp.data())) pldm_msg;

    [[maybe_unused]] auto co =
        inventoryManager.parseQueryDownstreamDevicesResponse(1, responseMsg,
                                                             respPayloadLength);
    stdexec::sync_wait(std::move(co));

    EXPECT_TRUE(outDownstreamComponentInfoMap.empty());
}

// DSP0267 Table 15: a SUCCESS completion code with
// NumberOfDownstreamDevices=0 means the FDP proxies nothing this round, even
// though it reports update support. Neither QueryDownstreamIdentifiers nor
// GetDownstreamFirmwareParameters should be issued for a table that is
// already known to be empty.
TEST_F(InventoryManagerTest, handleQueryDownstreamDevicesResponseZeroCount)
{
    constexpr size_t respPayloadLength = 10;
    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) + respPayloadLength>
        queryDownstreamDevicesResp{0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00,
                                   0x02, 0x00, 0x00, 0x00, 0x00, 0x00};
    const auto responseMsg = new (
        const_cast<unsigned char*>(queryDownstreamDevicesResp.data())) pldm_msg;

    auto co = inventoryManager.parseQueryDownstreamDevicesResponse(
        1, responseMsg, respPayloadLength);
    auto rc = stdexec::sync_wait(std::move(co));

    EXPECT_EQ(std::get<0>(rc.value()), PLDM_SUCCESS);
    // An empty entry is recorded for the EID rather than none, so a device
    // that previously had downstream devices does not keep a stale entry.
    ASSERT_TRUE(outDownstreamComponentInfoMap.contains(1));
    EXPECT_TRUE(outDownstreamComponentInfoMap.at(1).empty());
    ASSERT_TRUE(outDownstreamDescriptorMap.contains(1));
    EXPECT_TRUE(outDownstreamDescriptorMap.at(1).empty());
}

TEST_F(InventoryManagerTest,
       handleQueryDownstreamDevicesResponseZeroCountNotifiesInventory)
{
    constexpr size_t respPayloadLength = 10;
    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) + respPayloadLength>
        queryDownstreamDevicesResp{0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00,
                                   0x02, 0x00, 0x00, 0x00, 0x00, 0x00};
    const auto responseMsg = new (
        const_cast<unsigned char*>(queryDownstreamDevicesResp.data())) pldm_msg;

    std::vector<eid> notified;
    InventoryManager manager(
        &dBusHandler, reqHandler, instanceIdDb, nullptr, nullptr,
        [&notified](eid e) { notified.push_back(e); }, outDescriptorMap,
        outDownstreamDescriptorMap, outComponentInfoMap,
        outDownstreamComponentInfoMap);

    auto co = manager.parseQueryDownstreamDevicesResponse(
        1, responseMsg, respPayloadLength);
    auto rc = stdexec::sync_wait(std::move(co));

    ASSERT_TRUE(rc.has_value());
    EXPECT_EQ(std::get<0>(rc.value()), PLDM_SUCCESS);
    EXPECT_EQ(notified, std::vector<eid>{1});
}

TEST_F(InventoryManagerTest, getFirmwareParametersResponse)
{
    // constexpr uint16_t compCount = 2;
    // constexpr std::string_view activeCompImageSetVersion{"DeviceVer1.0"};
    const std::string activeCompVersion1{"Comp1v2.0"};
    const std::string activeCompVersion2{"Comp2v3.0"};
    constexpr uint16_t compClassification1 = 10;
    constexpr uint16_t compIdentifier1 = 300;
    constexpr uint8_t compClassificationIndex1 = 20;
    constexpr uint16_t compClassification2 = 16;
    constexpr uint16_t compIdentifier2 = 301;
    constexpr uint8_t compClassificationIndex2 = 30;

    constexpr size_t respPayloadLength1 = 119;
    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) + respPayloadLength1>
        getFirmwareParametersResp1{
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x01,
            0x0c, 0x00, 0x00, 0x44, 0x65, 0x76, 0x69, 0x63, 0x65, 0x56, 0x65,
            0x72, 0x31, 0x2e, 0x30, 0x0a, 0x00, 0x2c, 0x01, 0x14, 0x00, 0x00,
            0x00, 0x00, 0x01, 0x09, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x43,
            0x6f, 0x6d, 0x70, 0x31, 0x76, 0x32, 0x2e, 0x30, 0x10, 0x00, 0x2d,
            0x01, 0x1E, 0x00, 0x00, 0x00, 0x00, 0x01, 0x09, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x43, 0x6f, 0x6d, 0x70, 0x32, 0x76, 0x33, 0x2e,
            0x30};
    auto responseMsg1 =
        reinterpret_cast<const pldm_msg*>(getFirmwareParametersResp1.data());
    dbus::MctpInterfaces mctpInterfaces;
    [[maybe_unused]] auto co1 = inventoryManager.parseGetFWParametersResponse(
        1, responseMsg1, respPayloadLength1, messageError, resolution,
        mctpInterfaces);
    stdexec::sync_wait(std::move(co1));

    ComponentInfoMap componentInfoMap1{
        {1,
         {{std::make_pair(compClassification1, compIdentifier1),
           std::make_tuple(compClassificationIndex1, activeCompVersion1,
                           static_cast<uint16_t>(2))},
          {std::make_pair(compClassification2, compIdentifier2),
           std::make_tuple(compClassificationIndex2, activeCompVersion2,
                           static_cast<uint16_t>(2))}}}};
    EXPECT_EQ(outComponentInfoMap.size(), componentInfoMap1.size());
    EXPECT_EQ(outComponentInfoMap, componentInfoMap1);

    const std::string activeCompVersion3{"Comp3v4.0"};
    constexpr uint16_t compClassification3 = 2;
    constexpr uint16_t compIdentifier3 = 302;
    constexpr uint8_t compClassificationIndex3 = 40;

    constexpr size_t respPayloadLength2 = 119;
    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) + respPayloadLength2>
        getFirmwareParametersResp2{
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x01,
            0x0c, 0x00, 0x00, 0x44, 0x65, 0x76, 0x69, 0x63, 0x65, 0x56, 0x65,
            0x72, 0x32, 0x2e, 0x30, 0x02, 0x00, 0x2e, 0x01, 0x28, 0x00, 0x00,
            0x00, 0x00, 0x01, 0x09, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x43,
            0x6f, 0x6d, 0x70, 0x33, 0x76, 0x34, 0x2e, 0x30};
    auto responseMsg2 =
        reinterpret_cast<const pldm_msg*>(getFirmwareParametersResp2.data());
    [[maybe_unused]] auto co2 = inventoryManager.parseGetFWParametersResponse(
        2, responseMsg2, respPayloadLength2, messageError, resolution,
        mctpInterfaces);
    stdexec::sync_wait(std::move(co2));

    ComponentInfoMap componentInfoMap2{
        {1,
         {{std::make_pair(compClassification1, compIdentifier1),
           std::make_tuple(compClassificationIndex1, activeCompVersion1,
                           static_cast<uint16_t>(2))},
          {std::make_pair(compClassification2, compIdentifier2),
           std::make_tuple(compClassificationIndex2, activeCompVersion2,
                           static_cast<uint16_t>(2))}}},
        {2,
         {{std::make_pair(compClassification3, compIdentifier3),
           std::make_tuple(compClassificationIndex3, activeCompVersion3,
                           static_cast<uint16_t>(2))}}}};
    EXPECT_EQ(outComponentInfoMap.size(), componentInfoMap2.size());
    EXPECT_EQ(outComponentInfoMap, componentInfoMap2);
}

TEST_F(InventoryManagerTest, getFirmwareParametersResponseErrorCC)
{
    constexpr size_t respPayloadLength = 1;
    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) + respPayloadLength>
        getFirmwareParametersResp{0x00, 0x00, 0x00, 0x01};
    auto responseMsg =
        reinterpret_cast<const pldm_msg*>(getFirmwareParametersResp.data());
    dbus::MctpInterfaces mctpInterfaces;
    [[maybe_unused]] auto co = inventoryManager.parseGetFWParametersResponse(
        1, responseMsg, respPayloadLength, messageError, resolution,
        mctpInterfaces);
    EXPECT_EQ(outComponentInfoMap.size(), 0);
}

TEST_F(InventoryManagerTest, MultipleIdSameTypeIdentifiers)
{
    constexpr size_t respPayloadLength1 = 68;
    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) + respPayloadLength1>
        queryDeviceIdentifiersResp1{
            0x00, 0x00, 0x00, 0x00, 0x3E, 0x00, 0x00, 0x00, 0x05, 0x01, 0x00,
            0x04, 0x00, 0x0a, 0x0b, 0x0c, 0x0d, 0x01, 0x00, 0x04, 0x00, 0x0a,
            0x0b, 0x0c, 0x0e, 0x02, 0x00, 0x10, 0x00, 0x12, 0x44, 0xd2, 0x64,
            0x8d, 0x7d, 0x47, 0x18, 0xa0, 0x30, 0xfc, 0x8a, 0x56, 0x58, 0x7d,
            0x5b, 0xFF, 0xFF, 0x0B, 0x00, 0x01, 0x07, 0x4f, 0x70, 0x65, 0x6e,
            0x42, 0x4d, 0x43, 0x01, 0x02, 0xFF, 0xFF, 0x07, 0x00, 0x01, 0x03,
            0x53, 0x4B, 0x55, 0x01, 0x03};
    auto responseMsg1 =
        reinterpret_cast<const pldm_msg*>(queryDeviceIdentifiersResp1.data());
    [[maybe_unused]] auto co =
        inventoryManager.parseQueryDeviceIdentifiersResponse(
            1, responseMsg1, respPayloadLength1, messageError, resolution);
    stdexec::sync_wait(std::move(co));

    DescriptorMap descriptorMap1{
        {0x01,
         {{PLDM_FWUP_IANA_ENTERPRISE_ID,
           std::vector<uint8_t>{0x0a, 0x0b, 0x0c, 0x0d}},
          {PLDM_FWUP_IANA_ENTERPRISE_ID,
           std::vector<uint8_t>{0x0a, 0x0b, 0x0c, 0x0e}},
          {PLDM_FWUP_UUID,
           std::vector<uint8_t>{0x12, 0x44, 0xd2, 0x64, 0x8d, 0x7d, 0x47, 0x18,
                                0xa0, 0x30, 0xfc, 0x8a, 0x56, 0x58, 0x7d,
                                0x5b}},
          {PLDM_FWUP_VENDOR_DEFINED,
           std::make_tuple("OpenBMC", std::vector<uint8_t>{0x01, 0x02})},
          {PLDM_FWUP_VENDOR_DEFINED,
           std::make_tuple("SKU", std::vector<uint8_t>{0x01, 0x03})}}}};

    EXPECT_EQ(outDescriptorMap.size(), descriptorMap1.size());
    EXPECT_EQ(outDescriptorMap, descriptorMap1);
}

TEST_F(InventoryManagerTest, MultipleIdSameTypeInvalidIdentifiers)
{
    constexpr size_t respPayloadLength1 = 49;
    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) + respPayloadLength1>
        queryDeviceIdentifiersResp1{
            0x00, 0x00, 0x00, 0x00, 0x2b, 0x00, 0x00, 0x00, 0x03, 0x01, 0x00,
            0x04, 0x00, 0x0a, 0x0b, 0x0c, 0x0d, 0x02, 0x00, 0x10, 0x00, 0x12,
            0x44, 0xd2, 0x64, 0x8d, 0x7d, 0x47, 0x18, 0xa0, 0x30, 0xfc, 0x8a,
            0x56, 0x58, 0x7d, 0x5b, 0xFF, 0xFF, 0x0B, 0x00, 0x01, 0x07, 0x4f,
            0x70, 0x65, 0x6e, 0x42, 0x4d, 0x43, 0x01, 0x02};
    auto responseMsg1 =
        reinterpret_cast<const pldm_msg*>(queryDeviceIdentifiersResp1.data());
    [[maybe_unused]] auto co1 =
        inventoryManager.parseQueryDeviceIdentifiersResponse(
            1, responseMsg1, respPayloadLength1, messageError, resolution);
    stdexec::sync_wait(std::move(co1));

    DescriptorMap descriptorMap1{
        {0x01,
         {{PLDM_FWUP_IANA_ENTERPRISE_ID,
           std::vector<uint8_t>{0x0a, 0x0b, 0x0c, 0xd}},
          {PLDM_FWUP_UUID,
           std::vector<uint8_t>{0x12, 0x44, 0xd2, 0x64, 0x8d, 0x7d, 0x47, 0x18,
                                0xa0, 0x30, 0xfc, 0x8a, 0x56, 0x58, 0x7d,
                                0x5b}},
          {PLDM_FWUP_UUID,
           std::vector<uint8_t>{0x12, 0x44, 0xd2, 0x64, 0x8d, 0x7d}},
          {PLDM_FWUP_VENDOR_DEFINED,
           std::make_tuple("OpenBMC", std::vector<uint8_t>{0x01, 0x02})}}}};

    EXPECT_EQ(outDescriptorMap.size(), descriptorMap1.size());
    EXPECT_NE(outDescriptorMap, descriptorMap1);

    constexpr size_t respPayloadLength2 = 26;
    constexpr std::array<uint8_t, sizeof(pldm_msg_hdr) + respPayloadLength2>
        queryDeviceIdentifiersResp2{
            0x00, 0x00, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00, 0x01, 0x02,
            0x00, 0x10, 0x00, 0xF0, 0x18, 0x87, 0x8C, 0xCB, 0x7D, 0x49,
            0x43, 0x98, 0x00, 0xA0, 0x2F, 0x59, 0x9A, 0xCA, 0x02};
    auto responseMsg2 =
        reinterpret_cast<const pldm_msg*>(queryDeviceIdentifiersResp2.data());
    [[maybe_unused]] auto co2 =
        inventoryManager.parseQueryDeviceIdentifiersResponse(
            2, responseMsg2, respPayloadLength2, messageError, resolution);
    stdexec::sync_wait(std::move(co2));
    DescriptorMap descriptorMap2{
        {0x01,
         {{PLDM_FWUP_IANA_ENTERPRISE_ID,
           std::vector<uint8_t>{0x0a, 0x0b, 0x0c, 0xd}},
          {PLDM_FWUP_UUID,
           std::vector<uint8_t>{0x12, 0x44, 0xd2, 0x64, 0x8d, 0x7d, 0x47, 0x18,
                                0xa0, 0x30, 0xfc, 0x8a, 0x56, 0x58, 0x7d,
                                0x5b}},
          {PLDM_FWUP_VENDOR_DEFINED,
           std::make_tuple("SKU", std::vector<uint8_t>{0x12, 0x34, 0x56})},
          {PLDM_FWUP_VENDOR_DEFINED,
           std::make_tuple("OpenBMC", std::vector<uint8_t>{0x01, 0x02})}}},
        {0x02,
         {{PLDM_FWUP_UUID,
           std::vector<uint8_t>{0xF0, 0x18, 0x87, 0x8C, 0xCB, 0x7D, 0x49, 0x43,
                                0x98, 0x00, 0xA0, 0x2F, 0x59, 0x9A, 0xCA,
                                0x02}}}}};
    EXPECT_EQ(outDescriptorMap.size(), descriptorMap2.size());
    EXPECT_NE(outDescriptorMap, descriptorMap2);
}

TEST_F(InventoryManagerTest, identifierDiagnosticsFallBackWithoutNameCallback)
{
    std::array<uint8_t, sizeof(pldm_msg_hdr) + 1> response{};
    response.back() = PLDM_ERROR;
    const auto* message = reinterpret_cast<const pldm_msg*>(response.data());
    for (const pldm::eid eid : {0, 9, 255})
    {
        SCOPED_TRACE(static_cast<unsigned>(eid));
        diagnostics::CommandDiagnostic diagnostic;
        auto result = stdexec::sync_wait(
            inventoryManager.parseQueryDeviceIdentifiersResponse(
                eid, message, 1, messageError, resolution, &diagnostic));
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(std::get<0>(*result), PLDM_ERROR_INVALID_DATA);
        EXPECT_EQ(diagnostic.messageFacts().device,
                  "eid:" + std::to_string(eid));
    }

    // The setter can also explicitly clear a previously installed callback.
    inventoryManager.setDeviceNameCallback([](mctp_eid_t) {
        return std::string{"ERoT_BMC_0"};
    });
    inventoryManager.setDeviceNameCallback({});
    diagnostics::CommandDiagnostic diagnostic;
    auto result =
        stdexec::sync_wait(inventoryManager.parseQueryDeviceIdentifiersResponse(
            9, message, 1, messageError, resolution, &diagnostic));
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(std::get<0>(*result), PLDM_ERROR_INVALID_DATA);
    EXPECT_EQ(diagnostic.messageFacts().device, "eid:9");
}

TEST_F(InventoryManagerTest,
       identifierDiagnosticsPreserveInstalledCallbackResult)
{
    size_t calls = 0;
    inventoryManager.setDeviceNameCallback([&calls](mctp_eid_t eid) {
        EXPECT_EQ(eid, 9);
        ++calls;
        return std::string{};
    });
    std::array<uint8_t, sizeof(pldm_msg_hdr) + 1> response{};
    response.back() = PLDM_ERROR;
    const auto* message = reinterpret_cast<const pldm_msg*>(response.data());
    diagnostics::CommandDiagnostic diagnostic;
    auto result =
        stdexec::sync_wait(inventoryManager.parseQueryDeviceIdentifiersResponse(
            9, message, 1, messageError, resolution, &diagnostic));
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(std::get<0>(*result), PLDM_ERROR_INVALID_DATA);
    EXPECT_EQ(calls, 1U);
    EXPECT_TRUE(diagnostic.messageFacts().device.empty());
}

TEST_F(InventoryManagerTest, identifierDiagnosticsUseDeviceNameCallback)
{
    inventoryManager.setDeviceNameCallback([](mctp_eid_t eid) {
        if (eid == 9)
        {
            return std::string{"ERoT_BMC_0"};
        }
        return "eid:" + std::to_string(eid);
    });
    std::array<uint8_t, sizeof(pldm_msg_hdr) + 1> response{};
    response.back() = PLDM_ERROR;
    const auto* message = reinterpret_cast<const pldm_msg*>(response.data());
    for (const pldm::eid eid : {9, 10})
    {
        const std::string expected = eid == 9 ? "ERoT_BMC_0" : "eid:10";
        diagnostics::CommandDiagnostic diagnostic;
        stdexec::sync_wait(inventoryManager.parseQueryDeviceIdentifiersResponse(
            eid, message, 1, messageError, resolution, &diagnostic));
        EXPECT_EQ(diagnostic.messageFacts().device, expected);
    }
}

TEST_F(InventoryManagerTest, firmwareParameterDiagnosticsUseDeviceNameCallback)
{
    inventoryManager.setDeviceNameCallback([](mctp_eid_t eid) {
        if (eid == 9)
        {
            return std::string{"ERoT_BMC_0"};
        }
        return "eid:" + std::to_string(eid);
    });
    std::array<uint8_t, sizeof(pldm_msg_hdr) + 1> response{};
    response.back() = PLDM_ERROR;
    const auto* message = reinterpret_cast<const pldm_msg*>(response.data());
    dbus::MctpInterfaces interfaces;
    for (const pldm::eid eid : {9, 10})
    {
        const std::string expected = eid == 9 ? "ERoT_BMC_0" : "eid:10";
        diagnostics::CommandDiagnostic diagnostic;
        stdexec::sync_wait(inventoryManager.parseGetFWParametersResponse(
            eid, message, 1, messageError, resolution, interfaces, false,
            &diagnostic));
        EXPECT_EQ(diagnostic.messageFacts().device, expected);
    }
}
