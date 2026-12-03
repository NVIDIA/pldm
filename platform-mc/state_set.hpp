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
#pragma once
#include "libpldm/platform.h"

#include "common/types.hpp"
#include "common/utils.hpp"
#include "platform-mc/numeric_sensor.hpp"
#include "platform-mc/oem_base.hpp"

#include <xyz/openbmc_project/Association/Definitions/server.hpp>
#include <xyz/openbmc_project/Logging/Entry/server.hpp>

namespace pldm
{
namespace platform_mc
{

using Level = sdbusplus::xyz::openbmc_project::Logging::server::Entry::Level;
class StateEffecter;
class StateSensor;
class StateSet;

using StateSets = std::vector<std::shared_ptr<StateSet>>;
using namespace sdbusplus;
using Associations =
    std::vector<std::tuple<std::string, std::string, std::string>>;
using AssociationDefinitionsInft = sdbusplus::server::object_t<
    sdbusplus::xyz::openbmc_project::Association::server::Definitions>;

/** @brief The associations a new state set publishes for @p assoc: none
 *         while it has no endpoint, as before the system inventory is
 *         found. */
inline Associations toAssociations(const dbus::PathAssociation& assoc)
{
    if (assoc.path.empty())
    {
        return {};
    }
    return {{assoc.forward, assoc.reverse, assoc.path}};
}

class StateSet
{
  protected:
    uint16_t id;
    std::unique_ptr<AssociationDefinitionsInft> associationDefinitionsIntf =
        nullptr;
    uint8_t opState;

  public:
    StateSet(uint16_t id) : id(id), opState(0) {}
    virtual ~StateSet() = default;
    virtual void setValue(uint8_t value) = 0;
    virtual void setDefaultValue() = 0;
    virtual void setAssociation(
        std::vector<dbus::PathAssociation>& stateAssociations)
    {
        if (!associationDefinitionsIntf)
        {
            return;
        }
        Associations assocs{};

        for (const auto& assoc : stateAssociations)
        {
            assocs.emplace_back(
                std::make_tuple(assoc.forward.c_str(), assoc.reverse.c_str(),
                                assoc.path.c_str()));
        }
        associationDefinitionsIntf->associations(assocs);
    }

    virtual void associateNumericSensor(
        [[maybe_unused]] const EntityInfo& entityInfo,
        [[maybe_unused]] std::vector<std::shared_ptr<NumericSensor>>&
            numericSensors) {};

    virtual uint8_t getValue()
    {
        return 0;
    }

    virtual uint8_t getOpState()
    {
        return opState;
    }

    virtual void setOpState(uint8_t value)
    {
        opState = value;
    }

    uint16_t getStateSetId()
    {
        return id;
    }
    virtual std::string getStringStateType() const = 0;

    /** @brief Message ID, message argument, severity, event ID and impacted
     *         component for an event of the current state. A state set that
     *         logs no event returns an empty message ID:
     *         StateSensor::handleSensorEvent() then applies the event and
     *         creates no log entry. */
    virtual std::tuple<std::string, std::string, Level, std::string,
                       std::string>
        getEventData(
            [[maybe_unused]] utils::SensorEventInfo* sensorEventInfo) const = 0;
    virtual void updateSensorName([[maybe_unused]] std::string name) {};
};

class StateSetCreator
{
  public:
    static std::unique_ptr<StateSet> createSensor(
        uint16_t stateSetId, uint8_t compId, std::string& path,
        dbus::PathAssociation& stateAssociation, StateSensor* sensor);

    static std::unique_ptr<StateSet> createEffecter(
        uint16_t stateSetId, uint8_t compId, std::string& path,
        dbus::PathAssociation& stateAssociation, StateEffecter* effecter);
};

} // namespace platform_mc
} // namespace pldm
