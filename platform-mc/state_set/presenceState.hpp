/*
 * SPDX-FileCopyrightText: Copyright (c) 2021-2026 NVIDIA CORPORATION &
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

#include "libpldm/entity.h"
#include "libpldm/platform.h"

#include "../state_set.hpp"

#include <phosphor-logging/lg2.hpp>
#include <xyz/openbmc_project/State/Decorator/Availability/server.hpp>
#include <xyz/openbmc_project/State/PresenceState/server.hpp>

#include <algorithm>
#include <regex>
#include <string>
#include <string_view>

namespace pldm
{
namespace platform_mc
{

using PresenceStateIntf = sdbusplus::server::object_t<
    sdbusplus::xyz::openbmc_project::State::server::PresenceState>;
using PresenceAvailabilityIntf = sdbusplus::server::object_t<
    sdbusplus::xyz::openbmc_project::State::Decorator::server::Availability>;

/** @class StateSetPresenceState
 *
 *  Presence object of a plug sensor, the composite state sensor of a
 *  transceiver cage entity: the composite child that publishes
 *  State.PresenceState, State.Decorator.Availability and
 *  Association.Definitions for the Presence member (DSP0249 state set 13).
 *  Presence holds the last Present or Not Present value and is valid only
 *  while Available is true. The associations are the port binding only: one
 *  ("associated_port", "module_presence", <port>) per port of the cage.
 */
class StateSetPresenceState : public StateSet
{
  public:
    /** @brief Whether an entity type is a transceiver cage (DSP0249 entity
     *         types QSFP .. DSFP, 210 - 215).
     *
     *  @param[in] entityType - PDR entity type (logical bit tolerated)
     */
    static constexpr bool isTransceiverCageEntity(uint16_t entityType)
    {
        const uint16_t type = pdr::baseEntityType(entityType);
        return type >= PLDM_ENTITY_QSFP && type <= PLDM_ENTITY_DSFP;
    }

    /** @brief Forward and reverse names of the port binding */
    static constexpr auto portAssociationForward = "associated_port";
    static constexpr auto portAssociationReverse = "module_presence";

    /** @brief Longest object path element sanitizeName() produces */
    static constexpr size_t maxNameLength = 255;

    /** @brief Constructor
     *
     *  The presence object is published directly below the sensor, under
     *  the name the sensor gives the member, sanitized like a later name
     *  (updateSensorName()) so that a '/' in it adds no path level. A name
     *  that is empty or cannot be published, e.g. a path another composite
     *  member already owns because of duplicate AuxNames, is replaced by
     *  Id_<compId>.
     *
     *  @param[in] stateSetId - PLDM_STATESET_ID_PRESENCE
     *  @param[in] compId - composite sensor index
     *  @param[in] objectPath - composite child object path: the sensor
     *             path, '/' and the name of the member
     *  @param[in] stateAssociation - chassis/all_states association of the
     *             sensor; deliberately not published by this state set
     */
    StateSetPresenceState(
        uint16_t stateSetId, uint8_t compId, const std::string& objectPath,
        [[maybe_unused]] dbus::PathAssociation& stateAssociation) :
        StateSet(stateSetId), parentPath(sensorPathOf(objectPath))
    {
        const std::string defaultPath =
            parentPath + "/Id_" + std::to_string(compId);
        const std::string leaf = sanitizeName(
            std::string_view(objectPath)
                .substr(std::min(parentPath.size() + 1, objectPath.size())));
        const std::string path =
            leaf.empty() ? defaultPath : parentPath + "/" + leaf;

        try
        {
            publish(path, false, false, {});
        }
        catch (const std::exception& e)
        {
            if (path == defaultPath)
            {
                throw;
            }
            lg2::error(
                "Cannot publish presence object {PATH}, using {DEFAULT}: {ERROR}",
                "PATH", path, "DEFAULT", defaultPath, "ERROR", e);
            publish(defaultPath, false, false, {});
        }
    }

    ~StateSetPresenceState() = default;

    /** @brief Present (1) and Not Present (2) set Presence and make the
     *         reading Available. Any other value is no reading: Available
     *         goes false, Presence is kept. Every value of a member that is
     *         not enabled keeps the published state, and so does every value
     *         that arrives after setDefaultValue() and before the next
     *         reading. */
    void setValue(uint8_t value) override
    {
        if (readingRequired || getOpState() != PLDM_SENSOR_ENABLED)
        {
            return;
        }

        switch (value)
        {
            case PLDM_STATESET_PRESENCE_PRESENT:
                presenceIntf->presence(true);
                availabilityIntf->available(true);
                break;
            case PLDM_STATESET_PRESENCE_NOT_PRESENT:
                presenceIntf->presence(false);
                availabilityIntf->available(true);
                break;
            default:
                if (availabilityIntf->available())
                {
                    lg2::debug(
                        "Presence object {PATH} reports the unexpected value {VALUE}, Available goes false.",
                        "PATH", publishedPath, "VALUE", value);
                }
                availabilityIntf->available(false);
                break;
        }
    }

    /** @brief The reading is no longer valid (no response, decode error,
     *         error completion code, terminus offline): Available goes
     *         false, Presence is kept. Available stays false until the next
     *         reading: an event that is processed before it does not make
     *         the reading valid (see setValue()). */
    void setDefaultValue() override
    {
        availabilityIntf->available(false);
        readingRequired = true;
    }

    /** @brief The chassis/all_states tuple of the owning sensor is never
     *         published on the presence object: it takes no part in a health
     *         roll-up. */
    void setAssociation([[maybe_unused]] std::vector<dbus::PathAssociation>&
                            stateAssociations) override
    {}

    /** @brief A member whose DSP0248 operational state is not enabled
     *         (disabled, failed, statusUnknown, ...) carries no valid present
     *         state: Available goes false, Presence is kept.
     *
     *  @param[in] value - pldm_sensor_operational_state of the member
     */
    void setOpState(uint8_t value) override
    {
        // Only a reading reports the operational state
        // (SensorManager::getStateSensorReadings()): this is the next
        // reading.
        readingRequired = false;
        StateSet::setOpState(value);
        if (value == PLDM_SENSOR_ENABLED)
        {
            return;
        }
        if (availabilityIntf->available())
        {
            lg2::debug(
                "Presence object {PATH} reports operational state {OPSTATE}, Available goes false.",
                "PATH", publishedPath, "OPSTATE", value);
        }
        availabilityIntf->available(false);
    }

    /** @brief No Redfish event-log entry for presence transitions: the empty
     *         message ID makes StateSensor::handleSensorEvent() skip the log
     *         entry. */
    std::tuple<std::string, std::string, Level, std::string, std::string>
        getEventData([[maybe_unused]] utils::SensorEventInfo* sensorEventInfo)
            const override
    {
        return {"", "", Level::Informational, "", ""};
    }

    std::string getStringStateType() const override
    {
        return std::string("Presence");
    }

    /** @brief Move the presence object to the entity-manager supplied name
     *         with Presence, Available and the associations preserved. An
     *         empty name is ignored. A name that cannot be published, e.g. a
     *         path another composite member already owns because of
     *         duplicate AuxNames, is logged and the current name is kept. */
    void updateSensorName(std::string name) override
    {
        // Sanitize the leaf first so a '/' in an entity-manager or PDR
        // auxiliary name cannot move the object below an extra path segment.
        const auto leaf = sanitizeName(name);
        const auto path = parentPath + "/" + leaf;
        if (leaf.empty() || path == publishedPath)
        {
            return;
        }

        try
        {
            publish(path, presenceIntf->presence(),
                    availabilityIntf->available(),
                    associationsIntf->associations());
        }
        catch (const std::exception& e)
        {
            lg2::error(
                "Cannot rename presence object {PATH} to {NEW}, keeping the current name: {ERROR}",
                "PATH", publishedPath, "NEW", path, "ERROR", e);
            return;
        }

        lg2::info("Presence object renamed to {PATH}", "PATH", path);
    }

    /** @brief Publish the port binding found by an association pass in
     *         place of the published one, so that a binding found by an
     *         earlier pass does not stay next to it.
     *
     *  @param[in] associations - (forward, reverse, path) entries of the
     *             binding
     */
    void setPortBinding(const std::vector<dbus::PathAssociation>& associations)
    {
        Associations binding;
        binding.reserve(associations.size());
        for (const auto& association : associations)
        {
            binding.emplace_back(association.forward, association.reverse,
                                 association.path);
        }
        associationsIntf->associations(binding);
    }

    /** @brief Whether the presence object carries its port binding */
    bool isBoundToPort() const
    {
        const auto published = associationsIntf->associations();
        return std::ranges::any_of(published, [](const auto& association) {
            return std::get<1>(association) == portAssociationReverse;
        });
    }

    /** @brief The D-Bus object path the interfaces are published at */
    const std::string& getObjectPath() const
    {
        return publishedPath;
    }

  private:
    /** @brief A name as an object path element: every run of characters
     *         other than [A-Za-z0-9_] becomes '_', and the result is cut to
     *         maxNameLength characters. */
    static std::string sanitizeName(std::string_view name)
    {
        static const std::regex invalidChars("[^a-zA-Z0-9_]+");
        auto sanitized =
            std::regex_replace(std::string(name), invalidChars, "_");
        if (sanitized.size() > maxNameLength)
        {
            sanitized.resize(maxNameLength);
        }
        return sanitized;
    }

    /** @brief Object path of the owning sensor: @p objectPath up to the end
     *         of its PLDM_Sensor_<sensorId>_<tid> element. The name of the
     *         member follows that element and may hold a '/'. */
    static std::string sensorPathOf(const std::string& objectPath)
    {
        const auto element = objectPath.find("/PLDM_Sensor_");
        const auto end = element == std::string::npos
                             ? objectPath.rfind('/')
                             : objectPath.find('/', element + 1);
        return objectPath.substr(0, end);
    }

    /** @brief Create the three interfaces at path with the given values,
     *         announce them with a single InterfacesAdded (deferred signals,
     *         properties set first) and only then release the interfaces
     *         published before. A failure to register the path (sdbusplus
     *         throws when another object owns it) leaves the object
     *         untouched. */
    void publish(const std::string& path, bool presence, bool available,
                 const Associations& associations)
    {
        auto& bus = pldm::utils::DBusHandler::getBus();

        auto associationIntf = std::make_unique<AssociationDefinitionsInft>(
            bus, path.c_str(), AssociationDefinitionsInft::action::defer_emit);
        associationIntf->associations(associations, true);
        auto availableIntf = std::make_unique<PresenceAvailabilityIntf>(
            bus, path.c_str(), PresenceAvailabilityIntf::action::defer_emit);
        availableIntf->available(available, true);
        auto valueIntf = std::make_unique<PresenceStateIntf>(
            bus, path.c_str(), PresenceStateIntf::action::defer_emit);
        valueIntf->presence(presence, true);
        valueIntf->emit_object_added();

        // Replacing the members releases the old path (InterfacesRemoved).
        presenceIntf = std::move(valueIntf);
        availabilityIntf = std::move(availableIntf);
        associationsIntf = std::move(associationIntf);
        publishedPath = path;
    }

    std::unique_ptr<PresenceStateIntf> presenceIntf = nullptr;
    std::unique_ptr<PresenceAvailabilityIntf> availabilityIntf = nullptr;
    /** @brief The associations of the presence object: its port binding
     *         only, never the chassis/all_states tuple of the sensor (see
     *         setAssociation()) */
    std::unique_ptr<AssociationDefinitionsInft> associationsIntf = nullptr;
    /** @brief Object path of the owning state sensor; the composite child
     *         is published directly below it */
    std::string parentPath;
    /** @brief Object path the interfaces are currently published at */
    std::string publishedPath;
    /** @brief Set by setDefaultValue(), cleared by the next reading. While
     *         set, an event does not change the published state. */
    bool readingRequired = false;
};

} // namespace platform_mc
} // namespace pldm
