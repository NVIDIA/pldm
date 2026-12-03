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

// Tests of the presence object of a plug sensor (StateSetPresenceState): its
// readings and read failures, its name, its port binding and the refresh
// limit of a plug sensor whose presence object is bound to a port.

#include "libpldm/entity.h"
#include "libpldm/pdr.h"
#include "libpldm/platform.h"
#include "libpldm/state_set.h"

#include "common/instance_id.hpp"
#include "common/types.hpp"
#include "common/utils.hpp"
#include "oem/nvidia/platform-mc/oem_nvidia.hpp"
#include "oem/nvidia/platform-mc/state_set/memorySpareChannel.hpp"
#include "platform-mc/numeric_effecter.hpp"
#include "platform-mc/state_effecter.hpp"
#include "platform-mc/state_sensor.hpp"
#include "platform-mc/state_set.hpp"
#include "requester/handler.hpp"

#include <endian.h>

#include <sdeventplus/event.hpp>
#include <xyz/openbmc_project/Association/Definitions/server.hpp>
#include <xyz/openbmc_project/Inventory/Decorator/Area/server.hpp>
#include <xyz/openbmc_project/Inventory/Decorator/PortInfo/server.hpp>
#include <xyz/openbmc_project/Inventory/Item/NetworkInterface/server.hpp>
#include <xyz/openbmc_project/State/Decorator/Availability/server.hpp>
#include <xyz/openbmc_project/State/PresenceState/server.hpp>

#include <algorithm>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

// Private members of the presence object and the terminus are inspected
// directly, as the other platform-mc tests do.
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wkeyword-macro"
#endif
#define private public
#define protected public
#include "platform-mc/state_set/healthState.hpp"
#include "platform-mc/state_set/presenceState.hpp"
#include "platform-mc/terminus.hpp"
#undef protected
#undef private
#ifdef __clang__
#pragma clang diagnostic pop
#endif
#include "connectx9_pdr_repository.hpp"
#include "mock_terminus_manager.hpp"
#include "platform-mc/sensor_manager.hpp"
#include "platform-mc/terminus_manager.hpp"
#include "test/test_instance_id.hpp"

using namespace pldm;
using namespace pldm::platform_mc;
using namespace std::chrono;

namespace
{

constexpr auto devicePath =
    "/xyz/openbmc_project/inventory/system/chassis/presence_test";
constexpr auto cagePath =
    "/xyz/openbmc_project/inventory/system/chassis/presence_test/cage";
constexpr auto port0 =
    "/xyz/openbmc_project/inventory/system/chassis/presence_test/NIC_0/Ports/Port_0";
constexpr auto port1 =
    "/xyz/openbmc_project/inventory/system/chassis/presence_test/NIC_0/Ports/Port_1";

constexpr uint64_t presenceRefreshLimitInUsec =
    nvidia::boundPlugSensorRefreshLimitInUsec;
constexpr uint64_t rrRefreshLimitInUsec =
    DEFAULT_RR_REFRESH_LIMIT_IN_MS * 1000ULL;

/** @brief A state sensor on entity instance 1 of container 1 with one
 *         composite member per state set ID, created with the auxiliary
 *         names @p names if any. */
std::shared_ptr<StateSensor> makeStateSensor(
    uint8_t tid, uint16_t sensorId, uint16_t entityType,
    const std::vector<uint16_t>& stateSetIds,
    pldm::platform_mc::AuxiliaryNames* names = nullptr)
{
    const PossibleStates possibleStates{PLDM_STATESET_PRESENCE_PRESENT,
                                        PLDM_STATESET_PRESENCE_NOT_PRESENT};
    std::vector<StateSetData> sets;
    sets.reserve(stateSetIds.size());
    for (const auto stateSetId : stateSetIds)
    {
        sets.emplace_back(stateSetId, possibleStates);
    }
    StateSetInfo info{EntityInfo{1, entityType, 1}, sets};
    std::string associationPath = cagePath;
    return std::make_shared<StateSensor>(tid, false, sensorId, std::move(info),
                                         names, associationPath, nullptr);
}

/** @brief The object path of a state sensor; its composite members are
 *         published directly below it. */
std::string sensorPathOf(const StateSensor& sensor)
{
    return "/xyz/openbmc_project/state/PLDM_Sensor_" +
           std::to_string(sensor.sensorId) + "_" + std::to_string(sensor.tid);
}

/** @brief Report the operational state of a member, as a reading does
 *         before it applies the present state. */
void setOperationalState(const StateSensor& sensor, size_t member,
                         uint8_t opState)
{
    ASSERT_LT(member, sensor.stateSets.size());
    ASSERT_NE(nullptr, sensor.stateSets[member]);
    sensor.stateSets[member]->setOpState(opState);
}

StateSetPresenceState* presenceObjectOf(const StateSensor& sensor,
                                        size_t member = 0)
{
    if (member >= sensor.stateSets.size())
    {
        return nullptr;
    }
    return dynamic_cast<StateSetPresenceState*>(sensor.stateSets[member].get());
}

/** @brief One-member state sensor PDR, on container 1 unless told */
std::vector<uint8_t> makeStateSensorPdr(
    uint16_t sensorId, uint16_t entityType, uint16_t entityInstance,
    uint16_t stateSetId, uint16_t containerId = 1)
{
    return {0x0,
            0x0,
            0x0,
            0x1, // record handle
            0x1, // PDRHeaderVersion
            PLDM_STATE_SENSOR_PDR,
            0x0,
            0x0,  // recordChangeNumber
            0x0,
            0x11, // dataLength
            0,
            0,    // PLDMTerminusHandle
            static_cast<uint8_t>(sensorId & 0xFF),
            static_cast<uint8_t>((sensorId >> 8) & 0xFF),
            static_cast<uint8_t>(entityType & 0xFF),
            static_cast<uint8_t>((entityType >> 8) & 0xFF),
            static_cast<uint8_t>(entityInstance & 0xFF),
            static_cast<uint8_t>((entityInstance >> 8) & 0xFF),
            static_cast<uint8_t>(containerId & 0xFF),
            static_cast<uint8_t>((containerId >> 8) & 0xFF),
            PLDM_NO_INIT,
            false, // sensorAuxiliaryNamesPDR
            1,     // compositeSensorCount
            static_cast<uint8_t>(stateSetId & 0xFF),
            static_cast<uint8_t>((stateSetId >> 8) & 0xFF),
            0x1, // possibleStatesSize
            0x6};
}

/** @brief Entity Association PDR of container @p containerId; the entities
 *         are given in host order as (type, instance, container ID). */
std::vector<uint8_t> makeEntityAssociationPdr(
    uint16_t containerId, uint8_t associationType, const pldm_entity& container,
    const std::vector<pldm_entity>& contained)
{
    const auto toWire = [](const pldm_entity& entity) {
        return pldm_entity{htole16(entity.entity_type),
                           htole16(entity.entity_instance_num),
                           htole16(entity.entity_container_id)};
    };
    const size_t bodySize =
        sizeof(pldm_pdr_entity_association) - sizeof(pldm_entity) +
        contained.size() * sizeof(pldm_entity);
    std::vector<uint8_t> pdr(sizeof(pldm_pdr_hdr) + bodySize, 0);
    auto* hdr = reinterpret_cast<pldm_pdr_hdr*>(pdr.data());
    hdr->type = PLDM_PDR_ENTITY_ASSOCIATION;
    hdr->length = htole16(static_cast<uint16_t>(bodySize));
    auto* body = reinterpret_cast<pldm_pdr_entity_association*>(
        pdr.data() + sizeof(pldm_pdr_hdr));
    body->container_id = htole16(containerId);
    body->association_type = associationType;
    body->container = toWire(container);
    body->num_children = static_cast<uint8_t>(contained.size());
    for (size_t i = 0; i < contained.size(); ++i)
    {
        body->children[i] = toWire(contained[i]);
    }
    return pdr;
}

/** @brief The Entity Association PDR of container @p containerId among
 *         @p pdrs, for a test to edit; nullptr and a test failure without
 *         one. */
pldm_pdr_entity_association* entityAssociationOf(
    std::vector<std::vector<uint8_t>>& pdrs, uint16_t containerId)
{
    for (auto& pdr : pdrs)
    {
        if (pdr.size() <
                sizeof(pldm_pdr_hdr) + sizeof(pldm_pdr_entity_association) ||
            reinterpret_cast<const pldm_pdr_hdr*>(pdr.data())->type !=
                PLDM_PDR_ENTITY_ASSOCIATION)
        {
            continue;
        }
        auto* association = reinterpret_cast<pldm_pdr_entity_association*>(
            pdr.data() + sizeof(pldm_pdr_hdr));
        if (le16toh(association->container_id) == containerId)
        {
            return association;
        }
    }
    ADD_FAILURE() << "no Entity Association PDR of container " << containerId;
    return nullptr;
}

/** @brief Make the port channel @p channelId among @p pdrs hold the cable of
 *         container @p cableContainerId in place of the cable it holds. */
void setChannelCable(std::vector<std::vector<uint8_t>>& pdrs,
                     uint16_t channelId, uint16_t cableContainerId)
{
    auto* channel = entityAssociationOf(pdrs, channelId);
    if (channel == nullptr)
    {
        return;
    }
    for (size_t i = 0; i < channel->num_children; ++i)
    {
        if (le16toh(channel->children[i].entity_type) == PLDM_ENTITY_CABLE)
        {
            channel->children[i].entity_container_id =
                htole16(cableContainerId);
            return;
        }
    }
    ADD_FAILURE() << "no cable in the Entity Association PDR of container "
                  << channelId;
}

/** @brief The state sensor PDR of sensor @p sensorId among @p pdrs, for a
 *         test to edit; nullptr and a test failure without one. */
pldm_state_sensor_pdr* stateSensorPdrOf(std::vector<std::vector<uint8_t>>& pdrs,
                                        uint16_t sensorId)
{
    for (auto& pdr : pdrs)
    {
        if (pdr.size() < sizeof(pldm_state_sensor_pdr) ||
            reinterpret_cast<const pldm_pdr_hdr*>(pdr.data())->type !=
                PLDM_STATE_SENSOR_PDR)
        {
            continue;
        }
        auto* sensor = reinterpret_cast<pldm_state_sensor_pdr*>(pdr.data());
        if (le16toh(sensor->sensor_id) == sensorId)
        {
            return sensor;
        }
    }
    ADD_FAILURE() << "no state sensor PDR of sensor " << sensorId;
    return nullptr;
}

/** @brief The entities of port k and of cage k of the NIC of
 *         twoPortNicPdrs(), counted from 0, as (type, instance, container
 *         ID). */
pldm_entity nicPort(uint16_t k)
{
    return {PLDM_ENTITY_ETHERNET, static_cast<uint16_t>(k + 1), 1000};
}

pldm_entity nicConnector(uint16_t k)
{
    return {PLDM_ENTITY_CONNECTOR, static_cast<uint16_t>(k + 1), 100};
}

pldm_entity nicPlug(uint16_t k)
{
    return {PLDM_ENTITY_OSFP, 1, static_cast<uint16_t>(1040 + k)};
}

pldm_entity nicCable(uint16_t k)
{
    return {PLDM_ENTITY_CABLE, 1, static_cast<uint16_t>(1010 + k)};
}

/** @brief The PDRs of a NIC with two ports and two cages, each cage
 *         described as a ConnectX-9 describes its own
 *         (connectX9PdrRepository()).
 *
 *  Entities, as (type, instance, container ID):
 *   - the card (68, 1, 0) defines container 100 with the network controller
 *     (144, 1, 100) and connector k (185, k, 100);
 *   - the network controller defines container 1000 with port k
 *     (300, k, 1000);
 *   - connector k defines container 1040 + k - 1 with its plug
 *     (214, 1, 1040 + k - 1);
 *   - plug k defines container 1010 + k - 1 with its cable
 *     (187, 1, 1010 + k - 1);
 *   - a logical association per port channel, of the communication channel
 *     (6, k, 100) with container ID 1060 + k - 1, holds port k and the cable
 *     of one cage.
 *  Link-state sensor 200 + k - 1 is on port k and plug sensor 700 + k - 1 on
 *  plug k.
 *
 *  @param[in] channels - (port, cage) of each port channel, counted from 0
 */
std::vector<std::vector<uint8_t>> twoPortNicPdrs(
    const std::vector<std::pair<uint16_t, uint16_t>>& channels = {
        {0, 0}, {1, 1}})
{
    const pldm_entity card{PLDM_ENTITY_ADD_IN_CARD, 1, 0};
    const pldm_entity controller{PLDM_ENTITY_NETWORK_CONTROLLER, 1, 100};

    std::vector<std::vector<uint8_t>> pdrs;
    pdrs.emplace_back(makeEntityAssociationPdr(
        100, PLDM_ENTITY_ASSOCIAION_PHYSICAL, card,
        {controller, nicConnector(0), nicConnector(1)}));
    pdrs.emplace_back(
        makeEntityAssociationPdr(1000, PLDM_ENTITY_ASSOCIAION_PHYSICAL,
                                 controller, {nicPort(0), nicPort(1)}));
    for (uint16_t k = 0; k < 2; ++k)
    {
        pdrs.emplace_back(makeEntityAssociationPdr(
            nicPlug(k).entity_container_id, PLDM_ENTITY_ASSOCIAION_PHYSICAL,
            nicConnector(k), {nicPlug(k)}));
        pdrs.emplace_back(makeEntityAssociationPdr(
            nicCable(k).entity_container_id, PLDM_ENTITY_ASSOCIAION_PHYSICAL,
            nicPlug(k), {nicCable(k)}));
        pdrs.emplace_back(makeStateSensorPdr(
            static_cast<uint16_t>(200 + k), PLDM_ENTITY_ETHERNET,
            nicPort(k).entity_instance_num, PLDM_STATESET_ID_LINKSTATE,
            nicPort(k).entity_container_id));
        pdrs.emplace_back(makeStateSensorPdr(
            static_cast<uint16_t>(700 + k), PLDM_ENTITY_OSFP,
            nicPlug(k).entity_instance_num, PLDM_STATESET_ID_PRESENCE,
            nicPlug(k).entity_container_id));
    }
    for (const auto& [portIndex, cage] : channels)
    {
        pdrs.emplace_back(makeEntityAssociationPdr(
            static_cast<uint16_t>(1060 + portIndex),
            PLDM_ENTITY_ASSOCIAION_LOGICAL,
            {PLDM_ENTITY_COMM_CHANNEL, static_cast<uint16_t>(portIndex + 1),
             100},
            {nicPort(portIndex), nicCable(cage)}));
    }
    return pdrs;
}

std::shared_ptr<StateSensor> findSensor(const Terminus& terminus,
                                        uint16_t sensorId)
{
    for (const auto& sensor : terminus.stateSensors)
    {
        if (sensor->sensorId == sensorId)
        {
            return sensor;
        }
    }
    return nullptr;
}

using SensorPortInfo = std::tuple<PortType, std::string, uint64_t,
                                  std::vector<dbus::PathAssociation>>;

SensorPortInfo portInfoWith(
    const std::vector<dbus::PathAssociation>& associations)
{
    return std::make_tuple(PortType::BidirectionalPort, std::string(),
                           uint64_t{0}, associations);
}

/** @brief The SensorPortInfo of a link-state sensor bound to a port */
SensorPortInfo portInfoBoundTo(const std::string& port)
{
    return portInfoWith({{"associated_port", "associated_port", port}});
}

/** @brief The SensorPortInfo of a plug sensor that names its port */
SensorPortInfo portInfoOfPlugAt(const std::string& port)
{
    return portInfoWith(
        {{StateSetPresenceState::portAssociationForward,
          StateSetPresenceState::portAssociationReverse, port}});
}

/** @brief One OEM association pass of the terminus */
void runAssociationPass(Terminus& terminus)
{
    auto rc = stdexec::sync_wait(nvidia::nvidiaUpdateAssociations(terminus));
    ASSERT_TRUE(rc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*rc));
}

/** @brief The endpoints of the associations of a presence object */
std::vector<std::string> boundPortsOf(const StateSetPresenceState& presence)
{
    std::vector<std::string> ports;
    for (const auto& association : presence.associationsIntf->associations())
    {
        ports.emplace_back(std::get<2>(association));
    }
    return ports;
}

/** @brief The endpoints of the associations of the presence object of plug
 *         sensor @p sensorId; a test failure without such an object. */
std::vector<std::string> boundPortsOfPlug(const Terminus& terminus,
                                          uint16_t sensorId)
{
    const auto plug = findSensor(terminus, sensorId);
    for (size_t member = 0; plug && member < plug->stateSets.size(); ++member)
    {
        if (const auto* presence = presenceObjectOf(*plug, member))
        {
            return boundPortsOf(*presence);
        }
    }
    ADD_FAILURE() << "no presence object for sensor " << sensorId;
    return {};
}

/** @brief What nvidia::derivePlugPortBinding() finds for plug sensor
 *         @p sensorId; a test failure without such a sensor. */
nvidia::PlugPortBinding derivedBindingOf(Terminus& terminus, uint16_t sensorId)
{
    const auto plug = findSensor(terminus, sensorId);
    if (plug == nullptr)
    {
        ADD_FAILURE() << "no state sensor " << sensorId;
        return {};
    }
    return nvidia::derivePlugPortBinding(terminus, *plug);
}

} // namespace

class PresenceStateTest : public ::testing::Test
{
  protected:
    PresenceStateTest() :
        event(sdeventplus::Event::get_default()),
        reqHandler(nullptr, event, instanceIdDb, false, seconds(1), 2,
                   milliseconds(100)),
        terminusManager(event, reqHandler, instanceIdDb, termini, 0x8, nullptr)
    {}

    sdeventplus::Event event;
    TestInstanceIdDb instanceIdDb;
    requester::Handler<requester::Request> reqHandler;
    TerminusManager terminusManager;
    std::map<pldm::tid_t, std::shared_ptr<Terminus>> termini;
};

TEST_F(PresenceStateTest, transceiverCageEntityTypes)
{
    EXPECT_FALSE(
        StateSetPresenceState::isTransceiverCageEntity(PLDM_ENTITY_QSFP - 1));
    for (uint16_t entityType = PLDM_ENTITY_QSFP; entityType <= PLDM_ENTITY_DSFP;
         ++entityType)
    {
        EXPECT_TRUE(StateSetPresenceState::isTransceiverCageEntity(entityType));
        // The logical-entity bit does not change the type.
        EXPECT_TRUE(StateSetPresenceState::isTransceiverCageEntity(
            static_cast<uint16_t>(PLDM_ENTITY_LOGICAL | entityType)));
    }
    EXPECT_FALSE(
        StateSetPresenceState::isTransceiverCageEntity(PLDM_ENTITY_DSFP + 1));
    EXPECT_FALSE(
        StateSetPresenceState::isTransceiverCageEntity(PLDM_ENTITY_ETHERNET));
    EXPECT_FALSE(
        StateSetPresenceState::isTransceiverCageEntity(PLDM_ENTITY_PROC));
}

TEST_F(PresenceStateTest, creatorModelsPresenceOfTransceiverCagesOnly)
{
    // Presence on a cage entity (first and last of the range) creates the
    // presence object as the composite child Id_<member>.
    auto qsfp = makeStateSensor(0x60, 0x700, PLDM_ENTITY_QSFP,
                                {PLDM_STATESET_ID_PRESENCE});
    ASSERT_NE(nullptr, presenceObjectOf(*qsfp));
    EXPECT_EQ(presenceObjectOf(*qsfp)->getObjectPath(),
              "/xyz/openbmc_project/state/PLDM_Sensor_1792_96/Id_0");
    auto dsfp = makeStateSensor(0x60, 0x701, PLDM_ENTITY_DSFP,
                                {PLDM_STATESET_ID_PRESENCE});
    EXPECT_NE(nullptr, presenceObjectOf(*dsfp));

    // Processor and memory-controller presence keep the OEM class.
    auto proc = makeStateSensor(0x60, 0x702, PLDM_ENTITY_PROC,
                                {PLDM_STATESET_ID_PRESENCE});
    EXPECT_EQ(nullptr, presenceObjectOf(*proc));
    EXPECT_NE(nullptr, dynamic_cast<StateSetMemorySpareChannel*>(
                           proc->stateSets[0].get()));
    auto memory = makeStateSensor(0x60, 0x703, PLDM_ENTITY_MEMORY_CONTROLLER,
                                  {PLDM_STATESET_ID_PRESENCE});
    EXPECT_NE(nullptr, dynamic_cast<StateSetMemorySpareChannel*>(
                           memory->stateSets[0].get()));

    // Presence on any other entity type creates no object, and the Thermal
    // Trip member of a plug sensor is not modeled.
    auto board = makeStateSensor(0x60, 0x704, PLDM_ENTITY_SYS_BOARD,
                                 {PLDM_STATESET_ID_PRESENCE});
    EXPECT_EQ(nullptr, board->stateSets[0]);
    auto plug = makeStateSensor(
        0x60, 0x705, PLDM_ENTITY_OSFP,
        {PLDM_STATESET_ID_HEALTHSTATE, PLDM_STATESET_ID_PRESENCE,
         PLDM_STATE_SET_THERMAL_TRIP});
    ASSERT_EQ(plug->stateSets.size(), 3u);
    EXPECT_NE(nullptr, plug->stateSets[0]);
    EXPECT_NE(nullptr, presenceObjectOf(*plug, 1));
    EXPECT_EQ(nullptr, plug->stateSets[2]);
}

TEST_F(PresenceStateTest, presenceAndAvailableFollowReadingsAndOpState)
{
    auto sensor = makeStateSensor(0x61, 0x706, PLDM_ENTITY_OSFP,
                                  {PLDM_STATESET_ID_PRESENCE});
    auto* presence = presenceObjectOf(*sensor);
    ASSERT_NE(nullptr, presence);

    // Before the first reading.
    EXPECT_FALSE(presence->presenceIntf->presence());
    EXPECT_FALSE(presence->availabilityIntf->available());

    // A valid reading with an enabled member.
    setOperationalState(*sensor, 0, PLDM_SENSOR_ENABLED);
    sensor->updateReading(true, true, 0, PLDM_STATESET_PRESENCE_PRESENT);
    EXPECT_TRUE(presence->presenceIntf->presence());
    EXPECT_TRUE(presence->availabilityIntf->available());
    EXPECT_EQ(presence->getOpState(), PLDM_SENSOR_ENABLED);

    // A value that is neither Present nor Not Present is no reading:
    // Available false, Presence kept until the next valid reading.
    sensor->updateReading(true, true, 0, 0);
    EXPECT_TRUE(presence->presenceIntf->presence());
    EXPECT_FALSE(presence->availabilityIntf->available());
    sensor->updateReading(true, true, 0, PLDM_STATESET_PRESENCE_PRESENT);
    EXPECT_TRUE(presence->presenceIntf->presence());
    EXPECT_TRUE(presence->availabilityIntf->available());

    // A member whose operational state is not enabled: Available false,
    // the state is remembered, and neither the present state read with it
    // nor an event changes Presence.
    setOperationalState(*sensor, 0, PLDM_SENSOR_UNAVAILABLE);
    sensor->updateReading(true, true, 0, PLDM_STATESET_PRESENCE_NOT_PRESENT);
    EXPECT_TRUE(presence->presenceIntf->presence());
    EXPECT_FALSE(presence->availabilityIntf->available());
    EXPECT_EQ(presence->getOpState(), PLDM_SENSOR_UNAVAILABLE);
    sensor->handleSensorEvent(0, PLDM_STATESET_PRESENCE_NOT_PRESENT,
                              PLDM_STATESET_PRESENCE_PRESENT);
    EXPECT_TRUE(presence->presenceIntf->presence());
    EXPECT_FALSE(presence->availabilityIntf->available());

    // Not Present from an enabled member: Presence false, Available true
    // again.
    setOperationalState(*sensor, 0, PLDM_SENSOR_ENABLED);
    sensor->updateReading(true, true, 0, PLDM_STATESET_PRESENCE_NOT_PRESENT);
    EXPECT_FALSE(presence->presenceIntf->presence());
    EXPECT_TRUE(presence->availabilityIntf->available());

    // A response that cannot be used: Available false, Presence kept, and
    // an event that is processed before the next reading changes nothing.
    sensor->handleErrGetSensorReading();
    EXPECT_FALSE(presence->presenceIntf->presence());
    EXPECT_FALSE(presence->availabilityIntf->available());
    sensor->handleSensorEvent(0, PLDM_STATESET_PRESENCE_PRESENT,
                              PLDM_STATESET_PRESENCE_NOT_PRESENT);
    EXPECT_FALSE(presence->presenceIntf->presence());
    EXPECT_FALSE(presence->availabilityIntf->available());
    setOperationalState(*sensor, 0, PLDM_SENSOR_ENABLED);
    sensor->updateReading(true, true, 0, PLDM_STATESET_PRESENCE_NOT_PRESENT);
    EXPECT_FALSE(presence->presenceIntf->presence());
    EXPECT_TRUE(presence->availabilityIntf->available());

    // After a reading a presence event is applied; it has no event message,
    // so no log entry is created.
    std::vector<std::string> inventoryPaths{cagePath};
    sensor->setInventoryPaths(inventoryPaths, false);
    EXPECT_TRUE(presence->associationsIntf->associations().empty());
    sensor->handleSensorEvent(0, PLDM_STATESET_PRESENCE_PRESENT,
                              PLDM_STATESET_PRESENCE_NOT_PRESENT);
    EXPECT_TRUE(presence->presenceIntf->presence());
    EXPECT_TRUE(presence->availabilityIntf->available());

    const auto [message, arg, level, eventId, impacted] =
        presence->getEventData(nullptr);
    EXPECT_TRUE(message.empty());
    EXPECT_TRUE(arg.empty());
    EXPECT_EQ(presence->getStringStateType(), "Presence");
}

TEST_F(PresenceStateTest, readingAppliesOperationalStateBeforePresentState)
{
    constexpr pldm::tid_t tid = 0x67;
    MockTerminusManager mockTerminusManager(event, reqHandler, instanceIdDb,
                                            termini, 0x8, nullptr);
    SensorManager sensorManager(event, mockTerminusManager, termini, nullptr);
    ASSERT_TRUE(
        mockTerminusManager
            .mapTid(pldm::MctpInfo(
                        tid, "f72d6f90-5675-11ed-9b6a-0242ac120167",
                        "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe", 1,
                        std::nullopt,
                        "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe",
                        std::nullopt),
                    tid)
            .has_value());
    std::string uuid("00000000-0000-0000-0000-000000000703");
    termini[tid] = std::make_shared<Terminus>(
        tid, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid, mockTerminusManager);
    auto plug = makeStateSensor(tid, 0x730, PLDM_ENTITY_OSFP,
                                {PLDM_STATESET_ID_PRESENCE});
    termini[tid]->stateSensors.emplace_back(plug);
    auto* presence = presenceObjectOf(*plug);
    ASSERT_NE(nullptr, presence);

    const auto read = [&](uint8_t opState, uint8_t presentState) {
        std::vector<uint8_t> response{
            0x00,         PLDM_PLATFORM, PLDM_GET_STATE_SENSOR_READINGS,
            PLDM_SUCCESS, 0x01,          opState,
            presentState, presentState,  presentState};
        ASSERT_EQ(PLDM_SUCCESS, mockTerminusManager.enqueueResponse(response));
        auto rc =
            stdexec::sync_wait(sensorManager.getStateSensorReadings(plug));
        ASSERT_TRUE(rc.has_value());
        EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*rc));
    };

    // The present state of a member that is not enabled is not applied.
    read(PLDM_SENSOR_UNAVAILABLE, PLDM_STATESET_PRESENCE_PRESENT);
    EXPECT_FALSE(presence->presenceIntf->presence());
    EXPECT_FALSE(presence->availabilityIntf->available());

    read(PLDM_SENSOR_ENABLED, PLDM_STATESET_PRESENCE_PRESENT);
    EXPECT_TRUE(presence->presenceIntf->presence());
    EXPECT_TRUE(presence->availabilityIntf->available());

    read(PLDM_SENSOR_DISABLED, PLDM_STATESET_PRESENCE_NOT_PRESENT);
    EXPECT_TRUE(presence->presenceIntf->presence());
    EXPECT_FALSE(presence->availabilityIntf->available());

    read(PLDM_SENSOR_ENABLED, PLDM_STATESET_PRESENCE_NOT_PRESENT);
    EXPECT_FALSE(presence->presenceIntf->presence());
    EXPECT_TRUE(presence->availabilityIntf->available());

    termini.erase(tid);
}

TEST_F(PresenceStateTest, unusableResponseInvalidatesThePresenceReading)
{
    constexpr pldm::tid_t tid = 0x6B;
    MockTerminusManager mockTerminusManager(event, reqHandler, instanceIdDb,
                                            termini, 0x8, nullptr);
    SensorManager sensorManager(event, mockTerminusManager, termini, nullptr);
    ASSERT_TRUE(
        mockTerminusManager
            .mapTid(pldm::MctpInfo(
                        tid, "f72d6f90-5675-11ed-9b6a-0242ac12016b",
                        "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe", 1,
                        std::nullopt,
                        "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe",
                        std::nullopt),
                    tid)
            .has_value());
    std::string uuid("00000000-0000-0000-0000-000000000706");
    termini[tid] = std::make_shared<Terminus>(
        tid, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid, mockTerminusManager);

    // Health Critical and Presence Present, both members enabled.
    const std::vector<uint8_t> reading{
        0x00,
        PLDM_PLATFORM,
        PLDM_GET_STATE_SENSOR_READINGS,
        PLDM_SUCCESS,
        0x02,
        PLDM_SENSOR_ENABLED,
        PLDM_STATESET_HEALTH_STATE_CRITICAL,
        PLDM_STATESET_HEALTH_STATE_CRITICAL,
        PLDM_STATESET_HEALTH_STATE_CRITICAL,
        PLDM_SENSOR_ENABLED,
        PLDM_STATESET_PRESENCE_PRESENT,
        PLDM_STATESET_PRESENCE_PRESENT,
        PLDM_STATESET_PRESENCE_PRESENT};
    auto errorCompletionCode = reading;
    errorCompletionCode[3] = PLDM_ERROR;
    const std::vector<uint8_t> undecodable{
        0x00, PLDM_PLATFORM, PLDM_GET_STATE_SENSOR_READINGS, PLDM_SUCCESS};

    struct Failure
    {
        // The response to the failing read; none stands for no response.
        std::optional<std::vector<uint8_t>> response;
        // Whether the presence reading is still available afterwards.
        bool available;
        // What the Health member of the plug sensor reports afterwards.
        std::string health;
    };
    // A failed read resets every member of the sensor, as for every state
    // sensor: the presence reading is no longer available. A response that
    // cannot be used and a read without a response both count.
    const std::vector<Failure> failures{{undecodable, false, "OK"},
                                        {errorCompletionCode, false, "OK"},
                                        {std::nullopt, false, "OK"}};

    uint16_t sensorId = 0x770;
    for (const auto& failure : failures)
    {
        auto plug = makeStateSensor(
            tid, sensorId, PLDM_ENTITY_OSFP,
            {PLDM_STATESET_ID_HEALTHSTATE, PLDM_STATESET_ID_PRESENCE});
        termini[tid]->stateSensors.emplace_back(plug);
        auto* presence = presenceObjectOf(*plug, 1);
        ASSERT_NE(nullptr, presence);
        const auto read = [&](std::vector<uint8_t> response) {
            EXPECT_EQ(PLDM_SUCCESS,
                      mockTerminusManager.enqueueResponse(response));
            return stdexec::sync_wait(
                sensorManager.getStateSensorReadings(plug));
        };

        auto rc = read(reading);
        ASSERT_TRUE(rc.has_value());
        EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*rc));
        EXPECT_TRUE(presence->presenceIntf->presence());
        EXPECT_TRUE(presence->availabilityIntf->available());
        EXPECT_EQ("Critical",
                  std::get<1>(plug->stateSets[0]->getEventData(nullptr)));

        rc = failure.response ? read(*failure.response)
                              : stdexec::sync_wait(
                                    sensorManager.getStateSensorReadings(plug));
        ASSERT_TRUE(rc.has_value());
        // Presence is kept in every case.
        EXPECT_TRUE(presence->presenceIntf->presence());
        EXPECT_EQ(failure.available, presence->availabilityIntf->available());
        EXPECT_EQ(failure.health,
                  std::get<1>(plug->stateSets[0]->getEventData(nullptr)));

        // The next valid reading makes the presence reading available again.
        rc = read(reading);
        ASSERT_TRUE(rc.has_value());
        EXPECT_TRUE(presence->availabilityIntf->available());
        ++sensorId;
    }

    termini.erase(tid);
}

TEST_F(PresenceStateTest, eventAfterTheTerminusWentOfflineIsIgnored)
{
    std::string uuid("00000000-0000-0000-0000-00000000070e");
    Terminus terminus(0x6F, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.pdrs.emplace_back(makeStateSensorPdr(0x7E0, PLDM_ENTITY_OSFP, 1,
                                                  PLDM_STATESET_ID_PRESENCE));
    ASSERT_TRUE(terminus.parsePDRs());
    auto plug = findSensor(terminus, 0x7E0);
    ASSERT_NE(nullptr, plug);
    auto* presence = presenceObjectOf(*plug);
    ASSERT_NE(nullptr, presence);

    setOperationalState(*plug, 0, PLDM_SENSOR_ENABLED);
    plug->updateReading(true, true, 0, PLDM_STATESET_PRESENCE_PRESENT);
    EXPECT_TRUE(presence->presenceIntf->presence());
    EXPECT_TRUE(presence->availabilityIntf->available());

    // The terminus goes offline: Available false, Presence kept.
    terminus.setOffline();
    EXPECT_TRUE(presence->presenceIntf->presence());
    EXPECT_FALSE(presence->availabilityIntf->available());

    // An event of the terminus that is processed afterwards changes nothing,
    // whichever value it reports.
    plug->handleSensorEvent(0, PLDM_STATESET_PRESENCE_NOT_PRESENT,
                            PLDM_STATESET_PRESENCE_PRESENT);
    EXPECT_TRUE(presence->presenceIntf->presence());
    EXPECT_FALSE(presence->availabilityIntf->available());
    plug->handleSensorEvent(0, PLDM_STATESET_PRESENCE_PRESENT,
                            PLDM_STATESET_PRESENCE_NOT_PRESENT);
    EXPECT_TRUE(presence->presenceIntf->presence());
    EXPECT_FALSE(presence->availabilityIntf->available());

    // The first reading after the outage decides, and events are applied
    // again.
    setOperationalState(*plug, 0, PLDM_SENSOR_ENABLED);
    plug->updateReading(true, true, 0, PLDM_STATESET_PRESENCE_NOT_PRESENT);
    EXPECT_FALSE(presence->presenceIntf->presence());
    EXPECT_TRUE(presence->availabilityIntf->available());
    plug->handleSensorEvent(0, PLDM_STATESET_PRESENCE_PRESENT,
                            PLDM_STATESET_PRESENCE_NOT_PRESENT);
    EXPECT_TRUE(presence->presenceIntf->presence());
    EXPECT_TRUE(presence->availabilityIntf->available());

    // A first reading that reports the member as not enabled ends the wait
    // as well: the operational state rules from then on.
    terminus.setOffline();
    setOperationalState(*plug, 0, PLDM_SENSOR_UNAVAILABLE);
    plug->updateReading(true, true, 0, PLDM_STATESET_PRESENCE_NOT_PRESENT);
    EXPECT_TRUE(presence->presenceIntf->presence());
    EXPECT_FALSE(presence->availabilityIntf->available());
    setOperationalState(*plug, 0, PLDM_SENSOR_ENABLED);
    plug->updateReading(true, true, 0, PLDM_STATESET_PRESENCE_NOT_PRESENT);
    EXPECT_FALSE(presence->presenceIntf->presence());
    EXPECT_TRUE(presence->availabilityIntf->available());
}

TEST_F(PresenceStateTest, portBindingIsReplacedAndSurvivesRename)
{
    auto sensor = makeStateSensor(0x62, 0x707, PLDM_ENTITY_QSFPDD,
                                  {PLDM_STATESET_ID_PRESENCE});
    auto* presence = presenceObjectOf(*sensor);
    ASSERT_NE(nullptr, presence);
    EXPECT_FALSE(presence->isBoundToPort());

    const std::vector<dbus::PathAssociation> binding{
        {StateSetPresenceState::portAssociationForward,
         StateSetPresenceState::portAssociationReverse, port0}};
    presence->setPortBinding(binding);
    EXPECT_TRUE(presence->isBoundToPort());
    EXPECT_EQ(presence->associationsIntf->associations().size(), 1u);

    // The same binding again changes nothing; another port replaces it.
    presence->setPortBinding(binding);
    EXPECT_EQ(presence->associationsIntf->associations().size(), 1u);
    presence->setPortBinding(
        {{StateSetPresenceState::portAssociationForward,
          StateSetPresenceState::portAssociationReverse, port1}});
    ASSERT_EQ(presence->associationsIntf->associations().size(), 1u);
    EXPECT_EQ(std::get<2>(presence->associationsIntf->associations()[0]),
              port1);

    // The chassis/all_states tuple of the sensor is never published here.
    std::vector<dbus::PathAssociation> chassis{
        {"chassis", "all_states", cagePath}};
    presence->setAssociation(chassis);
    EXPECT_EQ(presence->associationsIntf->associations().size(), 1u);

    // Rename to the entity-manager name: the leaf is sanitized, Presence,
    // Available and the associations are preserved.
    sensor->updateReading(true, true, 0, PLDM_STATESET_PRESENCE_PRESENT);
    const std::string parent =
        std::filesystem::path(presence->getObjectPath()).parent_path();
    presence->updateSensorName("Plug/0 Presence");
    EXPECT_EQ(presence->getObjectPath(), parent + "/Plug_0_Presence");
    EXPECT_TRUE(presence->presenceIntf->presence());
    EXPECT_TRUE(presence->availabilityIntf->available());
    EXPECT_EQ(presence->associationsIntf->associations().size(), 1u);
    EXPECT_TRUE(presence->isBoundToPort());

    // The same name again is a no-op; an over-long name is truncated.
    presence->updateSensorName("Plug/0 Presence");
    EXPECT_EQ(presence->getObjectPath(), parent + "/Plug_0_Presence");
    presence->updateSensorName(std::string(300, 'a'));
    EXPECT_EQ(presence->getObjectPath(),
              parent + "/" +
                  std::string(StateSetPresenceState::maxNameLength, 'a'));
}

TEST_F(PresenceStateTest, renameCollisionKeepsTheCurrentName)
{
    // Two Presence members get positional AuxNames that collide after
    // sanitizing: the second cannot be published at the first one's path
    // and keeps its current name; nothing throws.
    auto sensor =
        makeStateSensor(0x63, 0x708, PLDM_ENTITY_OSFP,
                        {PLDM_STATESET_ID_PRESENCE, PLDM_STATESET_ID_PRESENCE});
    auto* first = presenceObjectOf(*sensor, 0);
    auto* second = presenceObjectOf(*sensor, 1);
    ASSERT_NE(nullptr, first);
    ASSERT_NE(nullptr, second);
    const std::string parent =
        std::filesystem::path(first->getObjectPath()).parent_path();

    pldm::platform_mc::AuxiliaryNames auxNames{{{"en", "Plug Presence"}},
                                               {{"en", "Plug/Presence"}}};
    EXPECT_NO_THROW(sensor->updateSensorNames(auxNames));
    EXPECT_EQ(first->getObjectPath(), parent + "/Plug_Presence");
    EXPECT_EQ(second->getObjectPath(), parent + "/Id_1");
    EXPECT_TRUE(second->associationsIntf->associations().empty());
}

TEST_F(PresenceStateTest, emptyNameIsIgnored)
{
    auto sensor = makeStateSensor(0x72, 0x7B1, PLDM_ENTITY_OSFP,
                                  {PLDM_STATESET_ID_PRESENCE});
    auto* presence = presenceObjectOf(*sensor);
    ASSERT_NE(nullptr, presence);
    const std::string unnamed = presence->getObjectPath();
    EXPECT_EQ(unnamed, sensorPathOf(*sensor) + "/Id_0");

    // An empty name, by itself and as the AuxName an association pass
    // applies, keeps the current name.
    presence->updateSensorName("");
    EXPECT_EQ(presence->getObjectPath(), unnamed);
    pldm::platform_mc::AuxiliaryNames auxNames{{{"en", ""}}};
    EXPECT_NO_THROW(sensor->updateSensorNames(auxNames));
    EXPECT_EQ(presence->getObjectPath(), unnamed);

    presence->updateSensorName("Plug");
    EXPECT_EQ(presence->getObjectPath(), sensorPathOf(*sensor) + "/Plug");
    presence->updateSensorName("");
    EXPECT_EQ(presence->getObjectPath(), sensorPathOf(*sensor) + "/Plug");
}

TEST_F(PresenceStateTest, nameGivenAtCreationFollowsTheRenameRules)
{
    // A '/' in the name adds no path level, at creation and on a later
    // rename.
    pldm::platform_mc::AuxiliaryNames slashed{{{"en", "Plug/0"}}};
    auto sensor = makeStateSensor(0x73, 0x7B2, PLDM_ENTITY_OSFP,
                                  {PLDM_STATESET_ID_PRESENCE}, &slashed);
    auto* presence = presenceObjectOf(*sensor);
    ASSERT_NE(nullptr, presence);
    EXPECT_EQ(presence->getObjectPath(), sensorPathOf(*sensor) + "/Plug_0");
    presence->updateSensorName("Cage 1");
    EXPECT_EQ(presence->getObjectPath(), sensorPathOf(*sensor) + "/Cage_1");

    // An empty name is replaced by the position in the sensor PDR.
    pldm::platform_mc::AuxiliaryNames empty{{{"en", "Health"}}, {{"en", ""}}};
    auto unnamed = makeStateSensor(
        0x73, 0x7B3, PLDM_ENTITY_OSFP,
        {PLDM_STATESET_ID_HEALTHSTATE, PLDM_STATESET_ID_PRESENCE}, &empty);
    presence = presenceObjectOf(*unnamed, 1);
    ASSERT_NE(nullptr, presence);
    EXPECT_EQ(presence->getObjectPath(), sensorPathOf(*unnamed) + "/Id_1");

    // Duplicate names: the presence object cannot be published at the path
    // of the Health member and falls back in the same way. The sensor is
    // created with both members.
    pldm::platform_mc::AuxiliaryNames duplicate{{{"en", "Plug"}},
                                                {{"en", "Plug"}}};
    std::shared_ptr<StateSensor> twice;
    ASSERT_NO_THROW(twice = makeStateSensor(0x73, 0x7B4, PLDM_ENTITY_OSFP,
                                            {PLDM_STATESET_ID_HEALTHSTATE,
                                             PLDM_STATESET_ID_PRESENCE},
                                            &duplicate));
    ASSERT_NE(nullptr, twice);
    EXPECT_NE(nullptr, twice->stateSets[0]);
    presence = presenceObjectOf(*twice, 1);
    ASSERT_NE(nullptr, presence);
    EXPECT_EQ(presence->getObjectPath(), sensorPathOf(*twice) + "/Id_1");
    EXPECT_FALSE(presence->availabilityIntf->available());
}

TEST_F(PresenceStateTest, boundPlugSensorIsReadAgainAfterItsRefreshLimit)
{
    std::string uuid("00000000-0000-0000-0000-000000000709");
    Terminus terminus(0x64, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.pdrs = platform_mc::test::connectX9PdrRepository();
    ASSERT_TRUE(terminus.parsePDRs());
    const auto plug = findSensor(terminus, 700);
    ASSERT_NE(nullptr, plug);
    const auto linkState = findSensor(terminus, 200);
    ASSERT_NE(nullptr, linkState);

    // Nothing reads the presence object of an unbound plug sensor: the
    // sensor keeps the round-robin limit of every state sensor.
    runAssociationPass(terminus);
    EXPECT_EQ(plug->refreshLimitInUsec, rrRefreshLimitInUsec);

    // The association pass that binds the presence object gives the plug
    // sensor, and no other sensor, the shorter limit.
    terminus.sensorPortInfoOverwriteTbl[200] = portInfoBoundTo(port0);
    runAssociationPass(terminus);
    EXPECT_EQ(plug->refreshLimitInUsec, presenceRefreshLimitInUsec);
    EXPECT_LT(presenceRefreshLimitInUsec, rrRefreshLimitInUsec);
    EXPECT_EQ(linkState->refreshLimitInUsec, rrRefreshLimitInUsec);

    // The plug sensor is read again once its reading is older than that.
    plug->setLastUpdatedTimeStamp(1000);
    EXPECT_FALSE(plug->needsUpdate(1000 + presenceRefreshLimitInUsec));
    EXPECT_TRUE(plug->needsUpdate(1000 + presenceRefreshLimitInUsec + 1));
}

TEST_F(PresenceStateTest, connectX9PlugSensorKeepsTheNameOfItsHealthMember)
{
    constexpr pldm::tid_t tid = 0x7C;
    std::string uuid("00000000-0000-0000-0000-000000000723");
    Terminus terminus(tid, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.pdrs = platform_mc::test::connectX9PdrRepository();
    ASSERT_TRUE(terminus.parsePDRs());

    // The members of plug sensor 700 in the order of the device record:
    // Health, Presence and Thermal Trip, which is not modeled.
    const auto plug = findSensor(terminus, 700);
    ASSERT_NE(nullptr, plug);
    ASSERT_EQ(plug->stateSets.size(), 3u);
    const auto* health =
        dynamic_cast<StateSetHealthState*>(plug->stateSets[0].get());
    ASSERT_NE(nullptr, health);
    const auto* presence = presenceObjectOf(*plug, 1);
    ASSERT_NE(nullptr, presence);
    EXPECT_EQ(nullptr, plug->stateSets[2]);
    const std::string sensorPath = sensorPathOf(*plug);
    EXPECT_EQ(health->objectPath, sensorPath + "/Id_0");
    EXPECT_EQ(presence->getObjectPath(), sensorPath + "/Id_1");

    // The PLDMDevice record of the device gives the plug sensor one name.
    pldm::em_device::PldmDevice record;
    record.networkAdapter = "NIC_0";
    record.auxNames = {{700, "NIC_0_Port_0_Plug"}};
    record.ports = {{200, "Port_0"}};
    terminus.loadDeviceRecord(record, devicePath);
    for (int pass = 0; pass < 2; ++pass)
    {
        auto rc = stdexec::sync_wait(terminus.updateAssociations());
        ASSERT_TRUE(rc.has_value());
        EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*rc));

        // The name goes to the Health member, the first modeled member, as
        // it does without a presence object; the presence object keeps the
        // name of its position.
        EXPECT_EQ(health->objectPath, sensorPath + "/NIC_0_Port_0_Plug");
        EXPECT_EQ(presence->getObjectPath(), sensorPath + "/Id_1");
    }
    EXPECT_TRUE(presence->isBoundToPort());
}

TEST_F(PresenceStateTest, connectX9RepositoryBindsItsPlugToPortOne)
{
    std::string uuid("00000000-0000-0000-0000-000000000720");
    Terminus terminus(0x7A, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.pdrs = platform_mc::test::connectX9PdrRepository();
    ASSERT_TRUE(terminus.parsePDRs());
    // The platform names two of the four ports of the NIC.
    terminus.sensorPortInfoOverwriteTbl[200] = portInfoBoundTo(port0);
    terminus.sensorPortInfoOverwriteTbl[201] = portInfoBoundTo(port1);

    // One cage: plug sensor 700 with Health, Presence and Thermal Trip, and
    // no second plug sensor. Four link-state sensors.
    const auto plug = findSensor(terminus, 700);
    ASSERT_NE(nullptr, plug);
    ASSERT_EQ(plug->stateSets.size(), 3u);
    EXPECT_EQ(nullptr, presenceObjectOf(*plug, 0));
    ASSERT_NE(nullptr, presenceObjectOf(*plug, 1));
    EXPECT_EQ(nullptr, presenceObjectOf(*plug, 2));
    EXPECT_EQ(nullptr, findSensor(terminus, 701));
    for (const uint16_t sensorId : {200, 201, 202, 203})
    {
        EXPECT_NE(nullptr, findSensor(terminus, sensorId));
    }

    // The plug defines container 1010 with its cable, and only the channel
    // of port 1 (container 1060) holds that cable.
    const auto binding = derivedBindingOf(terminus, 700);
    EXPECT_EQ(binding.linkStateSensorIds, std::vector<SensorID>{200});
    EXPECT_EQ(binding.channelIds, std::vector<ContainerID>{1060});
    EXPECT_FALSE(binding.configured);

    runAssociationPass(terminus);
    EXPECT_EQ(boundPortsOfPlug(terminus, 700), std::vector<std::string>{port0});
    EXPECT_EQ(plug->refreshLimitInUsec, presenceRefreshLimitInUsec);

    // Without a port for link-state sensor 200 the plug has no port: the
    // channels of the other ports hold cables that no record ties to it.
    terminus.sensorPortInfoOverwriteTbl.erase(200);
    EXPECT_TRUE(derivedBindingOf(terminus, 700).associations.empty());

    // The same repository, except that the container entity of the record of
    // container 1060 is an add-in card: that record is no port channel, and
    // the plug has no port.
    auto pdrs = platform_mc::test::connectX9PdrRepository();
    {
        auto* channel = entityAssociationOf(pdrs, 1060);
        ASSERT_NE(nullptr, channel);
        channel->container.entity_type = htole16(PLDM_ENTITY_ADD_IN_CARD);
    }
    Terminus other(0x7B, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                   terminusManager);
    other.pdrs = std::move(pdrs);
    ASSERT_TRUE(other.parsePDRs());
    other.sensorPortInfoOverwriteTbl[200] = portInfoBoundTo(port0);
    other.sensorPortInfoOverwriteTbl[201] = portInfoBoundTo(port1);
    EXPECT_TRUE(derivedBindingOf(other, 700).associations.empty());
    runAssociationPass(other);
    EXPECT_TRUE(boundPortsOfPlug(other, 700).empty());
}

TEST_F(PresenceStateTest, plugOfSeveralPortChannelsIsBoundToEachPort)
{
    // The ConnectX-9 repository with the channels of ports 2 to 4 holding
    // the cable of the plug, as the channel of port 1 does: one cage that
    // serves the four ports.
    auto pdrs = platform_mc::test::connectX9PdrRepository();
    for (const uint16_t channelId : {1061, 1062, 1063})
    {
        setChannelCable(pdrs, channelId, 1010);
    }
    std::string uuid("00000000-0000-0000-0000-000000000721");
    Terminus terminus(0x7C, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.pdrs = std::move(pdrs);
    ASSERT_TRUE(terminus.parsePDRs());
    // The platform names two of the four ports of the NIC.
    terminus.sensorPortInfoOverwriteTbl[200] = portInfoBoundTo(port0);
    terminus.sensorPortInfoOverwriteTbl[201] = portInfoBoundTo(port1);
    const auto plug = findSensor(terminus, 700);
    ASSERT_NE(nullptr, plug);

    // The ports of link-state sensors 200 and 201, in the order of their
    // channels; nothing for the ports of 202 and 203, which have no port
    // info.
    const auto binding = derivedBindingOf(terminus, 700);
    EXPECT_EQ(binding.linkStateSensorIds, (std::vector<SensorID>{200, 201}));
    EXPECT_EQ(binding.channelIds, (std::vector<ContainerID>{1060, 1061}));
    EXPECT_FALSE(binding.configured);
    ASSERT_EQ(binding.associations.size(), 2u);
    for (const auto& association : binding.associations)
    {
        EXPECT_EQ(association.forward,
                  StateSetPresenceState::portAssociationForward);
        EXPECT_EQ(association.reverse,
                  StateSetPresenceState::portAssociationReverse);
    }

    runAssociationPass(terminus);
    EXPECT_EQ(boundPortsOfPlug(terminus, 700),
              (std::vector<std::string>{port0, port1}));
    EXPECT_EQ(plug->refreshLimitInUsec, presenceRefreshLimitInUsec);

    // The binding a pass finds replaces the published one: the port of
    // link-state sensor 201 only, once sensor 200 has no port info.
    terminus.sensorPortInfoOverwriteTbl.erase(200);
    runAssociationPass(terminus);
    EXPECT_EQ(boundPortsOfPlug(terminus, 700), std::vector<std::string>{port1});
    EXPECT_EQ(plug->refreshLimitInUsec, presenceRefreshLimitInUsec);
}

TEST_F(PresenceStateTest, connectX9WithTwoCagesAndOnePortBindsItsFirstPlug)
{
    std::string uuid("00000000-0000-0000-0000-000000000723");
    Terminus terminus(0x90, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.pdrs = platform_mc::test::connectX9TwoCageOnePortPdrRepository();
    ASSERT_TRUE(terminus.parsePDRs());
    // The platform names two ports for the NIC.
    terminus.sensorPortInfoOverwriteTbl[200] = portInfoBoundTo(port0);
    terminus.sensorPortInfoOverwriteTbl[201] = portInfoBoundTo(port1);

    // Two cages, each with a plug sensor of Thermal Trip, Presence and
    // Health, and one link-state sensor.
    for (const uint16_t sensorId : {700, 701})
    {
        SCOPED_TRACE(sensorId);
        const auto plug = findSensor(terminus, sensorId);
        ASSERT_NE(nullptr, plug);
        ASSERT_EQ(plug->stateSets.size(), 3u);
        EXPECT_NE(nullptr, presenceObjectOf(*plug, 1));
    }
    EXPECT_NE(nullptr, findSensor(terminus, 200));
    EXPECT_EQ(nullptr, findSensor(terminus, 201));

    // The channel of port 1 (container 1060) holds the cable of the first
    // plug.
    const auto binding = derivedBindingOf(terminus, 700);
    EXPECT_EQ(binding.linkStateSensorIds, std::vector<SensorID>{200});
    EXPECT_EQ(binding.channelIds, std::vector<ContainerID>{1060});
    EXPECT_FALSE(binding.configured);
    // The second plug is instance 1 of container 1041 in the Entity
    // Association PDRs and its cable is in container 1011. No channel holds
    // that cable: the NIC has no port for the second cage.
    EXPECT_TRUE(derivedBindingOf(terminus, 701).associations.empty());

    runAssociationPass(terminus);
    EXPECT_EQ(boundPortsOfPlug(terminus, 700), std::vector<std::string>{port0});
    EXPECT_TRUE(boundPortsOfPlug(terminus, 701).empty());
    EXPECT_EQ(findSensor(terminus, 700)->refreshLimitInUsec,
              presenceRefreshLimitInUsec);
    EXPECT_EQ(findSensor(terminus, 701)->refreshLimitInUsec,
              rrRefreshLimitInUsec);
}

TEST_F(PresenceStateTest, connectX9WithTwoCagesAndTwoPortsBindsEachPlug)
{
    std::string uuid("00000000-0000-0000-0000-000000000724");
    Terminus terminus(0x91, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.pdrs = platform_mc::test::connectX9TwoCageTwoPortPdrRepository();
    ASSERT_TRUE(terminus.parsePDRs());
    terminus.sensorPortInfoOverwriteTbl[200] = portInfoBoundTo(port0);
    terminus.sensorPortInfoOverwriteTbl[201] = portInfoBoundTo(port1);

    // Two cages with a plug sensor each, and two link-state sensors.
    for (const uint16_t sensorId : {200, 201, 700, 701})
    {
        SCOPED_TRACE(sensorId);
        EXPECT_NE(nullptr, findSensor(terminus, sensorId));
    }

    // Plug sensor 700 names its plug as the Entity Association PDRs do: the
    // channel of port 1 (container 1060) holds its cable.
    auto binding = derivedBindingOf(terminus, 700);
    EXPECT_EQ(binding.linkStateSensorIds, std::vector<SensorID>{200});
    EXPECT_EQ(binding.channelIds, std::vector<ContainerID>{1060});
    // Plug sensor 701 is on instance 2 of container 1041, which no record
    // names. The records hold one plug in that container, instance 1, and
    // the channel of port 2 (container 1061) holds its cable.
    binding = derivedBindingOf(terminus, 701);
    EXPECT_EQ(binding.linkStateSensorIds, std::vector<SensorID>{201});
    EXPECT_EQ(binding.channelIds, std::vector<ContainerID>{1061});
    EXPECT_FALSE(binding.configured);

    runAssociationPass(terminus);
    EXPECT_EQ(boundPortsOfPlug(terminus, 700), std::vector<std::string>{port0});
    EXPECT_EQ(boundPortsOfPlug(terminus, 701), std::vector<std::string>{port1});
    for (const uint16_t sensorId : {700, 701})
    {
        const auto plug = findSensor(terminus, sensorId);
        ASSERT_NE(nullptr, plug);
        EXPECT_EQ(plug->refreshLimitInUsec, presenceRefreshLimitInUsec);
    }

    // Without a port for link-state sensor 201 the second plug has no port.
    terminus.sensorPortInfoOverwriteTbl.erase(201);
    EXPECT_TRUE(derivedBindingOf(terminus, 701).associations.empty());
}

TEST_F(PresenceStateTest, plugSensorOnAnUnnamedEntityNeedsOnePlugInItsContainer)
{
    using Pdrs = std::vector<std::vector<uint8_t>>;
    // The ConnectX-9 with two cages and two ports, where plug sensor 701 is
    // on an entity that no Entity Association PDR names, changed so that the
    // records do not give that plug sensor one plug; and the ports that plug
    // sensor 701 and an added plug sensor 702 are bound to.
    struct Variant
    {
        std::function<void(Pdrs&)> change;
        std::vector<std::string> portsOf701;
        std::vector<std::string> portsOf702;
    };
    const std::vector<Variant> variants{
        // The records hold a second plug in the container of the sensor.
        {[](Pdrs& pdrs) {
             pdrs.emplace_back(
                 makeEntityAssociationPdr(1041, PLDM_ENTITY_ASSOCIAION_PHYSICAL,
                                          {PLDM_ENTITY_CONNECTOR, 2, 100},
                                          {{PLDM_ENTITY_OSFP, 3, 1041}}));
         },
         {},
         {}},
        // A second plug sensor is on another entity of that container that
        // no record names.
        {[](Pdrs& pdrs) {
             pdrs.emplace_back(makeStateSensorPdr(
                 702, PLDM_ENTITY_OSFP, 3, PLDM_STATESET_ID_PRESENCE, 1041));
         },
         {},
         {}},
        // A second plug sensor is on the plug that the records name: that
        // one is bound.
        {[](Pdrs& pdrs) {
             pdrs.emplace_back(makeStateSensorPdr(
                 702, PLDM_ENTITY_OSFP, 1, PLDM_STATESET_ID_PRESENCE, 1041));
         },
         {},
         {port1}},
        // The plug sensor is on a cage of another type than the plug the
        // records hold in its container.
        {[](Pdrs& pdrs) {
             if (auto* sensor = stateSensorPdrOf(pdrs, 701))
             {
                 sensor->entity_type = htole16(PLDM_ENTITY_QSFP);
             }
         },
         {},
         {}},
        // The plug sensor names a container that no record defines.
        {[](Pdrs& pdrs) {
             if (auto* sensor = stateSensorPdrOf(pdrs, 701))
             {
                 sensor->container_id = htole16(1042);
             }
         },
         {},
         {}}};

    pldm::tid_t tid = 0x98;
    for (const auto& variant : variants)
    {
        SCOPED_TRACE(static_cast<int>(tid));
        std::string uuid("00000000-0000-0000-0000-000000000725");
        Terminus terminus(tid++, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                          terminusManager);
        terminus.pdrs =
            platform_mc::test::connectX9TwoCageTwoPortPdrRepository();
        variant.change(terminus.pdrs);
        ASSERT_TRUE(terminus.parsePDRs());
        terminus.sensorPortInfoOverwriteTbl[200] = portInfoBoundTo(port0);
        terminus.sensorPortInfoOverwriteTbl[201] = portInfoBoundTo(port1);

        runAssociationPass(terminus);
        EXPECT_EQ(boundPortsOfPlug(terminus, 700),
                  std::vector<std::string>{port0});
        EXPECT_EQ(boundPortsOfPlug(terminus, 701), variant.portsOf701);
        if (findSensor(terminus, 702) != nullptr)
        {
            EXPECT_EQ(boundPortsOfPlug(terminus, 702), variant.portsOf702);
        }
    }
}

TEST_F(PresenceStateTest, portBindingIsDerivedFromTheLinkStateSensor)
{
    std::string uuid("00000000-0000-0000-0000-000000000701");
    Terminus terminus(0x65, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    // The ConnectX-9: the port channel of container 1060 holds port 1 and
    // the cable of the plug of plug sensor 700. Link-state sensor 200 is on
    // port 1, link-state sensor 201 on port 2.
    terminus.pdrs = platform_mc::test::connectX9PdrRepository();
    ASSERT_TRUE(terminus.parsePDRs());
    auto plug = findSensor(terminus, 700);
    ASSERT_NE(nullptr, plug);
    auto* presence = presenceObjectOf(*plug, 1);
    ASSERT_NE(nullptr, presence);

    // No link-state sensor is bound to a port: nothing to derive.
    auto binding = nvidia::derivePlugPortBinding(terminus, *plug);
    EXPECT_TRUE(binding.associations.empty());
    EXPECT_TRUE(binding.linkStateSensorIds.empty());
    EXPECT_TRUE(binding.channelIds.empty());
    EXPECT_FALSE(binding.configured);

    // Only the link-state sensor of another port is bound.
    terminus.sensorPortInfoOverwriteTbl[201] = portInfoBoundTo(port1);
    binding = nvidia::derivePlugPortBinding(terminus, *plug);
    EXPECT_TRUE(binding.associations.empty());
    EXPECT_TRUE(binding.linkStateSensorIds.empty());

    // The link-state sensor on the port of the channel is bound: its port is
    // reused.
    terminus.sensorPortInfoOverwriteTbl[200] = portInfoBoundTo(port0);
    binding = nvidia::derivePlugPortBinding(terminus, *plug);
    ASSERT_EQ(binding.associations.size(), 1u);
    EXPECT_EQ(binding.associations[0].forward,
              StateSetPresenceState::portAssociationForward);
    EXPECT_EQ(binding.associations[0].reverse,
              StateSetPresenceState::portAssociationReverse);
    EXPECT_EQ(binding.associations[0].path, port0);
    EXPECT_EQ(binding.linkStateSensorIds, std::vector<SensorID>{200});
    EXPECT_EQ(binding.channelIds, std::vector<ContainerID>{1060});
    EXPECT_FALSE(binding.configured);

    // The binding is what the presence object publishes.
    EXPECT_FALSE(presence->isBoundToPort());
    presence->setPortBinding(binding.associations);
    EXPECT_TRUE(presence->isBoundToPort());
}

TEST_F(PresenceStateTest, associationPassReplacesThePortBinding)
{
    std::string uuid("00000000-0000-0000-0000-000000000704");
    Terminus terminus(0x69, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.pdrs = platform_mc::test::connectX9PdrRepository();
    ASSERT_TRUE(terminus.parsePDRs());
    auto plug = findSensor(terminus, 700);
    ASSERT_NE(nullptr, plug);
    auto* presence = presenceObjectOf(*plug, 1);
    ASSERT_NE(nullptr, presence);

    // A pass that finds no port: the plug sensor still gets its event info,
    // and keeps the round-robin refresh limit.
    auto eventInfo = std::make_shared<utils::SensorEventInfo>();
    terminus.sensorEventInfoOverwriteTbl[700] = eventInfo;
    runAssociationPass(terminus);
    EXPECT_TRUE(boundPortsOf(*presence).empty());
    EXPECT_EQ(plug->getSensorEventInfo(), eventInfo);
    EXPECT_EQ(plug->refreshLimitInUsec, rrRefreshLimitInUsec);

    // The port info of link-state sensor 200 arrives: the next pass binds
    // the presence object to the port of its channel.
    terminus.sensorPortInfoOverwriteTbl[200] = portInfoBoundTo(port0);
    runAssociationPass(terminus);
    EXPECT_EQ(boundPortsOf(*presence), std::vector<std::string>{port0});
    EXPECT_EQ(plug->refreshLimitInUsec, presenceRefreshLimitInUsec);

    // The binding a pass finds replaces the published one.
    terminus.sensorPortInfoOverwriteTbl[200] = portInfoBoundTo(port1);
    runAssociationPass(terminus);
    EXPECT_EQ(boundPortsOf(*presence), std::vector<std::string>{port1});

    // A pass that finds no binding keeps the published one.
    terminus.sensorPortInfoOverwriteTbl.clear();
    runAssociationPass(terminus);
    EXPECT_EQ(boundPortsOf(*presence), std::vector<std::string>{port1});
    EXPECT_TRUE(presence->isBoundToPort());
    EXPECT_EQ(plug->refreshLimitInUsec, presenceRefreshLimitInUsec);
}

TEST_F(PresenceStateTest, portInfoOfThePlugSensorWinsOverItsPortChannels)
{
    std::string uuid("00000000-0000-0000-0000-000000000722");
    Terminus terminus(0x6C, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.pdrs = platform_mc::test::connectX9PdrRepository();
    ASSERT_TRUE(terminus.parsePDRs());
    const auto plug = findSensor(terminus, 700);
    ASSERT_NE(nullptr, plug);
    terminus.sensorPortInfoOverwriteTbl[200] = portInfoBoundTo(port0);
    runAssociationPass(terminus);
    EXPECT_EQ(boundPortsOfPlug(terminus, 700), std::vector<std::string>{port0});

    // A SensorPortInfo configured for the plug sensor itself names its
    // ports, and the port channels are not read. Only an associated_port
    // entry names a port, and a port named twice is taken once.
    terminus.sensorPortInfoOverwriteTbl[700] = portInfoWith(
        {{"associated_port", "module_presence", port1},
         {"other", "reverse", cagePath},
         {"associated_port", "associated_port", port1}});
    auto binding = derivedBindingOf(terminus, 700);
    EXPECT_TRUE(binding.configured);
    ASSERT_EQ(binding.associations.size(), 1u);
    EXPECT_EQ(binding.associations[0].forward,
              StateSetPresenceState::portAssociationForward);
    EXPECT_EQ(binding.associations[0].reverse,
              StateSetPresenceState::portAssociationReverse);
    EXPECT_EQ(binding.associations[0].path, port1);
    EXPECT_TRUE(binding.linkStateSensorIds.empty());
    EXPECT_TRUE(binding.channelIds.empty());

    // It replaces the port of the channel on the presence object.
    runAssociationPass(terminus);
    EXPECT_EQ(boundPortsOfPlug(terminus, 700), std::vector<std::string>{port1});
    EXPECT_EQ(plug->refreshLimitInUsec, presenceRefreshLimitInUsec);

    // A record that names no port leaves the binding to the port channels,
    // and so does the removal of the record.
    terminus.sensorPortInfoOverwriteTbl[700] =
        portInfoWith({{"other", "reverse", cagePath}});
    binding = derivedBindingOf(terminus, 700);
    EXPECT_FALSE(binding.configured);
    ASSERT_EQ(binding.associations.size(), 1u);
    EXPECT_EQ(binding.associations[0].path, port0);
    EXPECT_EQ(binding.channelIds, std::vector<ContainerID>{1060});
    runAssociationPass(terminus);
    EXPECT_EQ(boundPortsOfPlug(terminus, 700), std::vector<std::string>{port0});
    terminus.sensorPortInfoOverwriteTbl.erase(700);
    runAssociationPass(terminus);
    EXPECT_EQ(boundPortsOfPlug(terminus, 700), std::vector<std::string>{port0});
    EXPECT_EQ(plug->refreshLimitInUsec, presenceRefreshLimitInUsec);
}

TEST_F(PresenceStateTest, linkStateEntryInThePortInfoOfThePlugSensorBindsIt)
{
    std::string uuid("00000000-0000-0000-0000-000000000723");
    Terminus terminus(0x74, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    // A plug sensor that no port channel ties to a port.
    terminus.pdrs.emplace_back(makeStateSensorPdr(0x7B5, PLDM_ENTITY_OSFP, 1,
                                                  PLDM_STATESET_ID_PRESENCE));
    ASSERT_TRUE(terminus.parsePDRs());
    const auto plug = findSensor(terminus, 0x7B5);
    ASSERT_NE(nullptr, plug);
    auto* presence = presenceObjectOf(*plug);
    ASSERT_NE(nullptr, presence);

    // Its port info is the entry of a link-state sensor. The port is
    // published with the reverse name of the port binding: the presence
    // object is bound and the plug sensor gets the presence refresh limit.
    terminus.sensorPortInfoOverwriteTbl[0x7B5] = portInfoBoundTo(port0);
    runAssociationPass(terminus);
    const Associations binding{
        {StateSetPresenceState::portAssociationForward,
         StateSetPresenceState::portAssociationReverse, port0}};
    EXPECT_EQ(presence->associationsIntf->associations(), binding);
    EXPECT_TRUE(presence->isBoundToPort());
    EXPECT_EQ(plug->refreshLimitInUsec, presenceRefreshLimitInUsec);

    // A record that names no port finds no binding here, so the published
    // one is kept.
    terminus.sensorPortInfoOverwriteTbl[0x7B5] =
        portInfoWith({{"other", "reverse", cagePath}});
    const auto derived = derivedBindingOf(terminus, 0x7B5);
    EXPECT_FALSE(derived.configured);
    EXPECT_TRUE(derived.associations.empty());
    runAssociationPass(terminus);
    EXPECT_EQ(presence->associationsIntf->associations(), binding);
}

TEST_F(PresenceStateTest, portChannelBindsEachPlugToItsPort)
{
    // What the presence object of a plug sensor is bound to.
    struct Bound
    {
        std::vector<SensorID> linkStateSensorIds;
        std::vector<ContainerID> channelIds;
        std::vector<std::string> ports;
    };
    // The NIC with two cages: the (port, cage) of each of its port channels,
    // counted from 0, and what plug sensors 700 and 701 are bound to.
    struct Layout
    {
        std::vector<std::pair<uint16_t, uint16_t>> channels;
        Bound firstPlug;
        Bound secondPlug;
    };
    const std::vector<Layout> layouts{
        // Each channel holds the cable of the cage with its own number.
        {{{0, 0}, {1, 1}}, {{200}, {1060}, {port0}}, {{201}, {1061}, {port1}}},
        // Crossed: port 1 serves the second cage and port 2 the first one.
        {{{0, 1}, {1, 0}}, {{201}, {1061}, {port1}}, {{200}, {1060}, {port0}}},
        // A channel for port 1 only: the second cage has no port.
        {{{0, 0}}, {{200}, {1060}, {port0}}, {}},
        // Both ports serve the first cage.
        {{{0, 0}, {1, 0}}, {{200, 201}, {1060, 1061}, {port0, port1}}, {}}};

    pldm::tid_t tid = 0x70;
    for (const auto& layout : layouts)
    {
        SCOPED_TRACE(static_cast<int>(tid));
        std::string uuid("00000000-0000-0000-0000-000000000710");
        Terminus terminus(tid++, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                          terminusManager);
        terminus.pdrs = twoPortNicPdrs(layout.channels);
        ASSERT_TRUE(terminus.parsePDRs());
        terminus.sensorPortInfoOverwriteTbl[200] = portInfoBoundTo(port0);
        terminus.sensorPortInfoOverwriteTbl[201] = portInfoBoundTo(port1);

        runAssociationPass(terminus);
        // A bound plug sensor is re-read after the presence refresh limit;
        // an unbound one keeps the round-robin limit.
        for (const auto& [sensorId, bound] :
             {std::pair<SensorID, const Bound&>{700, layout.firstPlug},
              std::pair<SensorID, const Bound&>{701, layout.secondPlug}})
        {
            SCOPED_TRACE(sensorId);
            const auto binding = derivedBindingOf(terminus, sensorId);
            EXPECT_EQ(binding.linkStateSensorIds, bound.linkStateSensorIds);
            EXPECT_EQ(binding.channelIds, bound.channelIds);
            EXPECT_EQ(boundPortsOfPlug(terminus, sensorId), bound.ports);
            const auto plug = findSensor(terminus, sensorId);
            ASSERT_NE(nullptr, plug);
            EXPECT_EQ(plug->refreshLimitInUsec,
                      bound.ports.empty() ? rrRefreshLimitInUsec
                                          : presenceRefreshLimitInUsec);
        }
    }
}

TEST_F(PresenceStateTest, portChannelBindingYieldsToPortInfoAndIsKept)
{
    std::string uuid("00000000-0000-0000-0000-000000000716");
    Terminus terminus(0x7E, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    terminus.pdrs = twoPortNicPdrs();
    ASSERT_TRUE(terminus.parsePDRs());
    terminus.sensorPortInfoOverwriteTbl[200] = portInfoBoundTo(port0);
    terminus.sensorPortInfoOverwriteTbl[201] = portInfoBoundTo(port1);
    runAssociationPass(terminus);
    EXPECT_EQ(boundPortsOfPlug(terminus, 700), std::vector<std::string>{port0});

    // A SensorPortInfo of the plug sensor replaces the port its channel
    // gives, and the port of the channel replaces it once that record is
    // gone.
    terminus.sensorPortInfoOverwriteTbl[700] = portInfoOfPlugAt(port1);
    runAssociationPass(terminus);
    EXPECT_EQ(boundPortsOfPlug(terminus, 700), std::vector<std::string>{port1});
    EXPECT_EQ(boundPortsOfPlug(terminus, 701), std::vector<std::string>{port1});
    terminus.sensorPortInfoOverwriteTbl.erase(700);
    runAssociationPass(terminus);
    EXPECT_EQ(boundPortsOfPlug(terminus, 700), std::vector<std::string>{port0});

    // A pass that finds a port for one plug sensor only keeps the binding of
    // the other one.
    terminus.sensorPortInfoOverwriteTbl.erase(201);
    runAssociationPass(terminus);
    EXPECT_EQ(boundPortsOfPlug(terminus, 700), std::vector<std::string>{port0});
    EXPECT_EQ(boundPortsOfPlug(terminus, 701), std::vector<std::string>{port1});

    // A pass that finds no port keeps the published bindings.
    terminus.sensorPortInfoOverwriteTbl.clear();
    runAssociationPass(terminus);
    EXPECT_EQ(boundPortsOfPlug(terminus, 700), std::vector<std::string>{port0});
    EXPECT_EQ(boundPortsOfPlug(terminus, 701), std::vector<std::string>{port1});
    for (const uint16_t sensorId : {700, 701})
    {
        const auto plug = findSensor(terminus, sensorId);
        ASSERT_NE(nullptr, plug);
        EXPECT_EQ(plug->refreshLimitInUsec, presenceRefreshLimitInUsec);
    }
}

TEST_F(PresenceStateTest, portChannelIsAnAssociationOfACommunicationChannel)
{
    // The NIC with two cages and one association that holds port 1 and the
    // cable of the first cage.
    struct Association
    {
        uint8_t type;
        uint16_t containerEntityType;
        // A second port in the association.
        bool twoPorts;
        // Whether the association is a port channel, so that the plug
        // sensor of the first cage is bound.
        bool channel;
    };
    const std::vector<Association> associations{
        {PLDM_ENTITY_ASSOCIAION_LOGICAL, PLDM_ENTITY_COMM_CHANNEL, false, true},
        // Neither the association type nor the logical bit of the entity
        // type is considered.
        {PLDM_ENTITY_ASSOCIAION_PHYSICAL, PLDM_ENTITY_COMM_CHANNEL, false,
         true},
        {PLDM_ENTITY_ASSOCIAION_LOGICAL,
         PLDM_ENTITY_LOGICAL | PLDM_ENTITY_COMM_CHANNEL, false, true},
        // The association of another entity is no port channel.
        {PLDM_ENTITY_ASSOCIAION_LOGICAL, PLDM_ENTITY_ADD_IN_CARD, false, false},
        {PLDM_ENTITY_ASSOCIAION_PHYSICAL, PLDM_ENTITY_ADD_IN_CARD, false,
         false},
        // Nor is one that holds two ports.
        {PLDM_ENTITY_ASSOCIAION_LOGICAL, PLDM_ENTITY_COMM_CHANNEL, true,
         false}};

    pldm::tid_t tid = 0x80;
    for (const auto& association : associations)
    {
        SCOPED_TRACE(static_cast<int>(tid));
        std::string uuid("00000000-0000-0000-0000-000000000715");
        Terminus terminus(tid++, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                          terminusManager);
        terminus.pdrs = twoPortNicPdrs({});
        std::vector<pldm_entity> held{nicPort(0), nicCable(0)};
        if (association.twoPorts)
        {
            held.push_back(nicPort(1));
        }
        terminus.pdrs.emplace_back(makeEntityAssociationPdr(
            1060, association.type, {association.containerEntityType, 1, 100},
            held));
        ASSERT_TRUE(terminus.parsePDRs());
        terminus.sensorPortInfoOverwriteTbl[200] = portInfoBoundTo(port0);
        terminus.sensorPortInfoOverwriteTbl[201] = portInfoBoundTo(port1);

        runAssociationPass(terminus);
        EXPECT_EQ(boundPortsOfPlug(terminus, 700),
                  association.channel ? std::vector<std::string>{port0}
                                      : std::vector<std::string>{});
        EXPECT_EQ(derivedBindingOf(terminus, 700).channelIds,
                  association.channel ? std::vector<ContainerID>{1060}
                                      : std::vector<ContainerID>{});
        EXPECT_TRUE(boundPortsOfPlug(terminus, 701).empty());
    }
}

TEST_F(PresenceStateTest, plugThatNoPortChannelNamesIsNotBound)
{
    // The NIC with two cages and at most one port channel, that of port 1,
    // which holds nothing of a container that a plug defines.
    const std::vector<std::optional<pldm_entity>> members{
        // No port channel at all.
        std::nullopt,
        // The plug itself, and its connector.
        nicPlug(0), nicConnector(0),
        // A cable in the container the plug is in, and one in a container
        // that no record defines.
        pldm_entity{PLDM_ENTITY_CABLE, 1, nicPlug(0).entity_container_id},
        pldm_entity{PLDM_ENTITY_CABLE, 1, 1013}};

    pldm::tid_t tid = 0x88;
    for (const auto& member : members)
    {
        SCOPED_TRACE(static_cast<int>(tid));
        std::string uuid("00000000-0000-0000-0000-000000000712");
        Terminus terminus(tid++, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                          terminusManager);
        terminus.pdrs = twoPortNicPdrs({});
        if (member)
        {
            terminus.pdrs.emplace_back(makeEntityAssociationPdr(
                1060, PLDM_ENTITY_ASSOCIAION_LOGICAL,
                {PLDM_ENTITY_COMM_CHANNEL, 1, 100}, {nicPort(0), *member}));
        }
        ASSERT_TRUE(terminus.parsePDRs());
        terminus.sensorPortInfoOverwriteTbl[200] = portInfoBoundTo(port0);
        terminus.sensorPortInfoOverwriteTbl[201] = portInfoBoundTo(port1);

        runAssociationPass(terminus);
        for (const uint16_t sensorId : {700, 701})
        {
            EXPECT_TRUE(
                derivedBindingOf(terminus, sensorId).associations.empty());
            EXPECT_TRUE(boundPortsOfPlug(terminus, sensorId).empty());
            const auto plug = findSensor(terminus, sensorId);
            ASSERT_NE(nullptr, plug);
            EXPECT_EQ(plug->refreshLimitInUsec, rrRefreshLimitInUsec);
        }
    }

    // Cages and ports that share a container and are numbered alike, every
    // link-state sensor with a port, and no Entity Association PDR: nothing
    // ties a cage to a port.
    std::string uuid("00000000-0000-0000-0000-000000000713");
    Terminus terminus(0x6D, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    for (uint16_t k = 1; k <= 2; ++k)
    {
        terminus.pdrs.emplace_back(
            makeStateSensorPdr(static_cast<uint16_t>(0x7C0 + k),
                               PLDM_ENTITY_OSFP, k, PLDM_STATESET_ID_PRESENCE));
        terminus.pdrs.emplace_back(makeStateSensorPdr(
            static_cast<uint16_t>(0x7C2 + k), PLDM_ENTITY_ETHERNET, k,
            PLDM_STATESET_ID_LINKSTATE));
    }
    ASSERT_TRUE(terminus.parsePDRs());
    terminus.sensorPortInfoOverwriteTbl[0x7C3] = portInfoBoundTo(port0);
    terminus.sensorPortInfoOverwriteTbl[0x7C4] = portInfoBoundTo(port1);
    runAssociationPass(terminus);
    EXPECT_TRUE(boundPortsOfPlug(terminus, 0x7C1).empty());
    EXPECT_TRUE(boundPortsOfPlug(terminus, 0x7C2).empty());

    // The port info of a plug sensor itself binds that plug sensor; the
    // other one stays unbound.
    terminus.sensorPortInfoOverwriteTbl[0x7C2] = portInfoOfPlugAt(port1);
    runAssociationPass(terminus);
    EXPECT_TRUE(boundPortsOfPlug(terminus, 0x7C1).empty());
    EXPECT_EQ(boundPortsOfPlug(terminus, 0x7C2),
              std::vector<std::string>{port1});
    const auto secondPlug = findSensor(terminus, 0x7C2);
    ASSERT_NE(nullptr, secondPlug);
    EXPECT_EQ(secondPlug->refreshLimitInUsec, presenceRefreshLimitInUsec);
}

TEST_F(PresenceStateTest, deviceRecordBindsThePlugSensorToItsPort)
{
    constexpr pldm::tid_t tid = 0x6A;
    std::string uuid("00000000-0000-0000-0000-000000000705");
    Terminus terminus(tid, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid,
                      terminusManager);
    auto plug = makeStateSensor(
        tid, 0x760, PLDM_ENTITY_OSFP,
        {PLDM_STATESET_ID_HEALTHSTATE, PLDM_STATESET_ID_PRESENCE,
         PLDM_STATE_SET_THERMAL_TRIP});
    terminus.stateSensors.emplace_back(plug);
    terminus.stateSensors.emplace_back(makeStateSensor(
        tid, 0x761, PLDM_ENTITY_ETHERNET, {PLDM_STATESET_ID_LINKSTATE}));
    // The plug defines container 10 with its cable, and the port channel of
    // container 20 holds the port and that cable.
    terminus.pdrs.emplace_back(makeEntityAssociationPdr(
        10, PLDM_ENTITY_ASSOCIAION_PHYSICAL, {PLDM_ENTITY_OSFP, 1, 1},
        {{PLDM_ENTITY_CABLE, 1, 10}}));
    terminus.pdrs.emplace_back(makeEntityAssociationPdr(
        20, PLDM_ENTITY_ASSOCIAION_LOGICAL, {PLDM_ENTITY_COMM_CHANNEL, 1, 1},
        {{PLDM_ENTITY_ETHERNET, 1, 1}, {PLDM_ENTITY_CABLE, 1, 10}}));
    ASSERT_TRUE(terminus.parsePDRs());
    auto* presence = presenceObjectOf(*plug, 1);
    ASSERT_NE(nullptr, presence);
    const std::string presencePath = presence->getObjectPath();

    // The PLDMDevice record of the device names the plug sensor and gives
    // the link-state sensor its port below the network adapter.
    pldm::em_device::PldmDevice record;
    record.networkAdapter = "NIC_0";
    record.auxNames = {{0x760, "NIC_0_Port_0_Plug"}};
    record.ports = {{0x761, "Port_0"}};
    terminus.loadDeviceRecord(record, devicePath);

    auto rc = stdexec::sync_wait(terminus.updateAssociations());
    ASSERT_TRUE(rc.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*rc));

    // The name goes to the Health member. The presence object keeps its
    // path and carries the port binding only, not the parent of the record.
    EXPECT_EQ(presence->getObjectPath(), presencePath);
    const Associations binding{
        {StateSetPresenceState::portAssociationForward,
         StateSetPresenceState::portAssociationReverse,
         std::string(devicePath) + "/NetworkAdapters/NIC_0/Ports/Port_0"}};
    EXPECT_EQ(presence->associationsIntf->associations(), binding);
}
