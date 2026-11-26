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

#include "libpldm/pldm.h"

#include "common/instance_id.hpp"
#include "common/platform_defs.hpp"
#include "common/types.hpp"
#include "event_manager.hpp"
#include "platform_manager.hpp"
#include "requester/mctp_endpoint_discovery.hpp"
#include "sensor_manager.hpp"
#include "terminus_manager.hpp"
#ifdef ENABLE_NST
#include "nst_participant.hpp"
#include "nst_readout.hpp"
#endif

namespace pldm
{
namespace platform_mc
{
using namespace pldm::pdr;
using pldm::platform::PLDM_OEM_EVENT_CLASS_0xF3;
using pldm::platform::PLDM_OEM_EVENT_CLASS_0xFD;
using pldm::platform::PLDM_OEM_EVENT_CLASS_ERROR_COUNTER;
using pldm::platform::PLDM_OEM_EVENT_CLASS_PCIE_PORT_INFO;
using pldm::platform::PLDM_OEM_EVENT_CLASS_PCIE_TELEMETRY;
using pldm::platform::PLDM_OEM_EVENT_CLASS_PCOREDUMP;

/**
 * @brief Manager
 *
 * This class handles all the aspect of the PLDM Platform Monitoring and Control
 * specification for the MCTP devices
 */
class Manager : public pldm::MctpDiscoveryHandlerIntf
{
  public:
    Manager() = delete;
    Manager(const Manager&) = delete;
    Manager(Manager&&) = delete;
    Manager& operator=(const Manager&) = delete;
    Manager& operator=(Manager&&) = delete;
    ~Manager() override = default;

    explicit Manager(sdeventplus::Event& event,
                     requester::Handler<requester::Request>& handler,
                     InstanceIdDb& instanceIdDb,
                     fw_update::Manager& fwUpdateManager, bool verbose = false,
                     bool numericSensorsWithoutAuxName = false) :
        fwUpdateManager(fwUpdateManager),
        terminusManager(event, handler, instanceIdDb, termini, BmcMctpEid, this,
                        numericSensorsWithoutAuxName),
        platformManager(terminusManager, termini),
        sensorManager(event, terminusManager, termini, this, verbose),
        eventManager(terminusManager, termini, fwUpdateManager, platformManager,
                     sensorManager, verbose),
        verbose(verbose)
    {}

    exec::task<int> beforeDiscoverTerminus()
    {
        co_return PLDM_SUCCESS;
    }

    exec::task<int> afterDiscoverTerminus()
    {
        auto rc = co_await platformManager.initTerminus();
        co_return rc;
    }

    /** @brief Helper function to invoke registered handlers for
     *         the added MCTP endpoints
     *
     *  @param[in] mctpInfos - list information of the MCTP endpoints
     */
    void handleMctpEndpoints(const MctpInfos& mctpInfos,
                             const dbus::MctpInterfaces&) override
    {
        terminusManager.discoverMctpTerminus(mctpInfos);
    }

    /** @brief Load the terminus config of the configured endpoints from EM.
     *         Called before handleMctpEndpoints() for the same endpoints, so
     *         the config is in place when the terminus is created.
     *
     *  @param[in] configurations - EM config path to MctpInfo
     */
    void handleConfigurations(const Configurations& configurations) override
    {
        terminusManager.loadTerminusConfigFromEm(configurations,
                                                 pldm::utils::DBusHandler());
    }

    /** @brief Helper function to invoke registered handlers for
     *         the removed MCTP endpoints
     *
     *  @param[in] mctpInfos - list information of the MCTP endpoints
     */
    void handleRemovedMctpEndpoints(const MctpInfos& mctpInfos) override
    {
        for (const auto& mctpInfo : mctpInfos)
        {
            const auto& uuid = std::get<1>(mctpInfo);
            auto terminus = terminusManager.getTerminus(uuid);
            if (terminus && terminus->doesSupport(PLDM_PLATFORM))
            {
                sensorManager.setOffline(terminus->getTid());
            }
        }
    }

    void updateMctpEndpointAvailability(const MctpInfo& mctpInfo,
                                        Availability availability) override
    {
        const auto& uuid = std::get<1>(mctpInfo);
        auto terminus = terminusManager.getTerminus(uuid);
        if (terminus && terminus->doesSupport(PLDM_PLATFORM))
        {
            if (availability)
            {
                sensorManager.setOnline(terminus->getTid());
            }
            else
            {
                sensorManager.setOffline(terminus->getTid());
            }
        }
    }

    void onlineMctpEndpoint(const UUID& uuid,
                            [[maybe_unused]] const eid& eid) override
    {
        auto terminus = terminusManager.getTerminus(uuid);
        if (terminus && terminus->doesSupport(PLDM_PLATFORM))
        {
            sensorManager.setOnline(terminus->getTid());
        }
    }

    void offlineMctpEndpoint(const UUID& uuid,
                             [[maybe_unused]] const eid& eid) override
    {
        auto terminus = terminusManager.getTerminus(uuid);
        if (terminus && terminus->doesSupport(PLDM_PLATFORM))
        {
            sensorManager.setOffline(terminus->getTid());
        }
    }

    std::optional<mctp_eid_t> getActiveEidByName(
        [[maybe_unused]] const std::string& terminusName) override
    {
        return std::nullopt;
    }

    void startSensorPolling()
    {
        sensorManager.startPolling();
    }

    void stopSensorPolling()
    {
        sensorManager.stopPolling();
    }

    int handleCperEvent(const pldm_msg* request, size_t payloadLength,
                        uint8_t /* formatVersion */, uint8_t tid,
                        size_t eventDataOffset, uint8_t& platformEventStatus,
                        uint8_t eventClass)
    {
        auto eventData = reinterpret_cast<const uint8_t*>(request->payload) +
                         eventDataOffset;
        auto eventDataSize = payloadLength - eventDataOffset;
        eventManager.handlePlatformEvent(tid, eventClass, eventData,
                                         eventDataSize, platformEventStatus);
        return PLDM_SUCCESS;
    }

    /**
     * @brief Handles a pushed PLDM PDRRepositoryChgEvent (DSP0248 Table 24,
     *        event class 0x04).
     *
     * SatMC pushes this event (like the 0xF3 inventory event) when its PDR
     * repository changes incrementally — e.g. DRAM temp sensors appearing after
     * the CPU MB2 component comes up. Routes it into the platform-mc
     * EventManager so the PDR repository and derived D-Bus sensor/inventory
     * objects are reconciled. Without this registration the event would fall to
     * the classic libpldmresponder host-PDR handler and platform-mc would never
     * react.
     */
    int handlePdrRepositoryChgEvent(
        const pldm_msg* request, size_t payloadLength,
        uint8_t /* formatVersion */, uint8_t tid, size_t eventDataOffset,
        uint8_t& platformEventStatus)
    {
        if (eventDataOffset > payloadLength)
        {
            return PLDM_ERROR_INVALID_LENGTH;
        }
        auto eventData = reinterpret_cast<const uint8_t*>(request->payload) +
                         eventDataOffset;
        auto eventDataSize = payloadLength - eventDataOffset;
        eventManager.handlePlatformEvent(tid, PLDM_PDR_REPOSITORY_CHG_EVENT,
                                         eventData, eventDataSize,
                                         platformEventStatus);
        return PLDM_SUCCESS;
    }

    /**
     * @brief Handles the Active Firmware Version Change Event.
     *
     * @param request Pointer to the PLDM message.
     * @param payloadLength Length of the payload in the PLDM message.
     * @param formatVersion Format version of the PLDM message (unused in this
     * function).
     * @param tid PLDM Terminus ID.
     * @param eventDataOffset Offset in the message where event data begins.
     * @param[out] platformEventStatus Status of platform event, to
     * be set by this function.
     * @return int Returns 0 on success, or an error code on failure.
     */
    int handleActiveFWVersionChangeEvent(
        const pldm_msg* request, size_t payloadLength,
        uint8_t /* formatVersion */, uint8_t tid, size_t eventDataOffset,
        uint8_t& platformEventStatus)
    {
        auto eventData = reinterpret_cast<const uint8_t*>(request->payload) +
                         eventDataOffset;
        auto eventDataSize = payloadLength - eventDataOffset;
        eventManager.handlePlatformEvent(tid, PLDM_OEM_EVENT_CLASS_0xFB,
                                         eventData, eventDataSize,
                                         platformEventStatus);
        return PLDM_SUCCESS;
    }

    int handleSmbiosEvent(const pldm_msg* request, size_t payloadLength,
                          uint8_t /* formatVersion */, uint8_t tid,
                          size_t eventDataOffset, uint8_t& platformEventStatus)
    {
        auto eventData = reinterpret_cast<const uint8_t*>(request->payload) +
                         eventDataOffset;
        auto eventDataSize = payloadLength - eventDataOffset;
        eventManager.handlePlatformEvent(tid, PLDM_OEM_EVENT_CLASS_0xFC,
                                         eventData, eventDataSize,
                                         platformEventStatus);
        return PLDM_SUCCESS;
    }

    /** @brief OEM task to do OEM event polling
     *
     *  @param[in] tid - Destination TID
     *  @return coroutine return_value - PLDM completion code
     */
    exec::task<int> oemPollForPlatformEvent(pldm_tid_t tid);

    int handleInventoryJsonEvent(const pldm_msg* request, size_t payloadLength,
                                 uint8_t /* formatVersion */, uint8_t tid,
                                 size_t eventDataOffset,
                                 uint8_t& platformEventStatus)
    {
        auto eventData = reinterpret_cast<const uint8_t*>(request->payload) +
                         eventDataOffset;
        auto eventDataSize = payloadLength - eventDataOffset;
        eventManager.handlePlatformEvent(tid, PLDM_OEM_EVENT_CLASS_0xF3,
                                         eventData, eventDataSize,
                                         platformEventStatus);
        return PLDM_SUCCESS;
    }

    /**
     * @brief Handles the Telemetry Management Event (0xFD).
     *
     * This event is used for terminus-initiated PLDM Type 2 telemetry
     * management, supporting operations like Live Firmware Activation
     * (LFA) where telemetry monitoring needs to be paused and resumed.
     *
     * @param request Pointer to the PLDM message.
     * @param payloadLength Length of the payload in the PLDM message.
     * @param formatVersion Format version of the PLDM message (unused).
     * @param tid PLDM Terminus ID.
     * @param eventDataOffset Offset in the message where event data begins.
     * @param[out] platformEventStatus Status of platform event.
     * @return int Returns PLDM_SUCCESS on success, or an error code on failure.
     */
    int handleTelemetryManagementEvent(
        const pldm_msg* request, size_t payloadLength,
        uint8_t /* formatVersion */, uint8_t tid, size_t eventDataOffset,
        uint8_t& platformEventStatus)
    {
        auto eventData = reinterpret_cast<const uint8_t*>(request->payload) +
                         eventDataOffset;
        auto eventDataSize = payloadLength - eventDataOffset;
        eventManager.handlePlatformEvent(tid, PLDM_OEM_EVENT_CLASS_0xFD,
                                         eventData, eventDataSize,
                                         platformEventStatus);
        return PLDM_SUCCESS;
    }

    int handlePldmMessagePollEvent(
        const pldm_msg* request, size_t payloadLength,
        uint8_t /* formatVersion */, uint8_t tid, size_t eventDataOffset,
        uint8_t& platformEventStatus)
    {
        auto eventData = reinterpret_cast<const uint8_t*>(request->payload) +
                         eventDataOffset;
        auto eventDataSize = payloadLength - eventDataOffset;
        pldm_message_poll_event poll_event{};
        auto rc = decode_pldm_message_poll_event_data(eventData, eventDataSize,
                                                      &poll_event);
        if (rc != PLDM_SUCCESS)
        {
            return PLDM_ERROR;
        }

        uint8_t eventDataFormatVersion = poll_event.format_version;

        if (eventDataFormatVersion != 0x01)
        {
            return PLDM_ERROR_INVALID_DATA;
        }

        eventManager.handlePlatformEvent(tid, PLDM_MESSAGE_POLL_EVENT,
                                         eventData, eventDataSize,
                                         platformEventStatus);
        return PLDM_SUCCESS;
    }

    int handleSensorEvent(const pldm_msg* request, size_t payloadLength,
                          uint8_t /* formatVersion */, uint8_t tid,
                          size_t eventDataOffset, uint8_t& platformEventStatus)
    {
        auto eventData = reinterpret_cast<const uint8_t*>(request->payload) +
                         eventDataOffset;
        auto eventDataSize = payloadLength - eventDataOffset;
        eventManager.handlePlatformEvent(tid, PLDM_SENSOR_EVENT, eventData,
                                         eventDataSize, platformEventStatus);
        return PLDM_SUCCESS;
    }

    /**
     * @brief Handles the CPER Error Counter Event (0xF0).
     *
     * This event is sent by SatMC containing CPER error counter data.
     */
    int handleErrorCounterEvent(const pldm_msg* request, size_t payloadLength,
                                uint8_t /* formatVersion */, uint8_t tid,
                                size_t eventDataOffset,
                                uint8_t& platformEventStatus)
    {
        if (eventDataOffset > payloadLength)
        {
            return PLDM_ERROR_INVALID_LENGTH;
        }
        auto eventData = reinterpret_cast<const uint8_t*>(request->payload) +
                         eventDataOffset;
        auto eventDataSize = payloadLength - eventDataOffset;
        eventManager.handlePlatformEvent(
            tid, PLDM_OEM_EVENT_CLASS_ERROR_COUNTER, eventData, eventDataSize,
            platformEventStatus);
        return PLDM_SUCCESS;
    }

    /**
     * @brief Handles the PCIe Telemetry Event (0xF1).
     *
     * This event is sent by SatMC containing PCIe telemetry data.
     */
    int handlePcieTelemetryEvent(const pldm_msg* request, size_t payloadLength,
                                 uint8_t /* formatVersion */, uint8_t tid,
                                 size_t eventDataOffset,
                                 uint8_t& platformEventStatus)
    {
        if (eventDataOffset > payloadLength)
        {
            return PLDM_ERROR_INVALID_LENGTH;
        }
        auto eventData = reinterpret_cast<const uint8_t*>(request->payload) +
                         eventDataOffset;
        auto eventDataSize = payloadLength - eventDataOffset;
        eventManager.handlePlatformEvent(
            tid, PLDM_OEM_EVENT_CLASS_PCIE_TELEMETRY, eventData, eventDataSize,
            platformEventStatus);
        return PLDM_SUCCESS;
    }

    /**
     * @brief Handles the PCIe Port Info Event (0xF4).
     *
     * Dedicated SatMC event carrying per-root-port link speed/width. Only a
     * thin forwarder; the decode + D-Bus publish live in the OEM module
     * (oem/nvidia/platform-mc/pcie_port_info.cpp).
     */
    int handlePciePortInfoEvent(const pldm_msg* request, size_t payloadLength,
                                uint8_t /* formatVersion */, uint8_t tid,
                                size_t eventDataOffset,
                                uint8_t& platformEventStatus)
    {
        if (eventDataOffset > payloadLength)
        {
            return PLDM_ERROR_INVALID_LENGTH;
        }
        auto eventData = reinterpret_cast<const uint8_t*>(request->payload) +
                         eventDataOffset;
        auto eventDataSize = payloadLength - eventDataOffset;
        eventManager.handlePlatformEvent(
            tid, PLDM_OEM_EVENT_CLASS_PCIE_PORT_INFO, eventData, eventDataSize,
            platformEventStatus);
        return PLDM_SUCCESS;
    }

    /**
     * @brief Handles the PCoreDump Event (0xF2).
     *
     * This event is sent by SatMC containing PCoreDump data.
     */
    int handlePCoreDumpEvent(const pldm_msg* request, size_t payloadLength,
                             uint8_t /* formatVersion */, uint8_t tid,
                             size_t eventDataOffset,
                             uint8_t& platformEventStatus)
    {
        if (eventDataOffset > payloadLength)
        {
            return PLDM_ERROR_INVALID_LENGTH;
        }
        auto eventData = reinterpret_cast<const uint8_t*>(request->payload) +
                         eventDataOffset;
        auto eventDataSize = payloadLength - eventDataOffset;
        eventManager.handlePlatformEvent(tid, PLDM_OEM_EVENT_CLASS_PCOREDUMP,
                                         eventData, eventDataSize,
                                         platformEventStatus);
        return PLDM_SUCCESS;
    }

    exec::task<int> pollForPlatformEvent(tid_t tid)
    {
        auto it = termini.find(tid);
        if (it != termini.end())
        {
            auto& terminus = it->second;
            co_await eventManager.pollForPlatformEventTask(
                tid, terminus->maxBufferSize, terminus->pollDataTransferHandle);
            terminus->pollEvent = false;
        }
        co_return PLDM_SUCCESS;
    }

    exec::task<int> resumeTerminus(tid_t tid)
    {
        auto it = termini.find(tid);
        if (it != termini.end())
        {
            auto& terminus = it->second;
            if (!terminus->doesSupport(PLDM_PLATFORM))
            {
                terminus->resumed = true;
                co_return PLDM_SUCCESS;
            }

            auto rc = co_await terminusManager.resumeTid(tid);
            if (rc != PLDM_SUCCESS)
            {
                co_return rc;
            }

            rc = co_await platformManager.initEventReceiver(tid);
            if (rc != PLDM_SUCCESS)
            {
                co_return rc;
            }
            terminus->resumed = true;
        }
        co_return PLDM_SUCCESS;
    }

    /** @brief Get reference to TerminusManager
     *
     *  @return TerminusManager& - Reference to the terminus manager
     */
    TerminusManager& getTerminusManager()
    {
        return terminusManager;
    }

#ifdef ENABLE_NST
    /** @brief Publish the NST read-out of every device pldmd registered
     *         (one com.nvidia.Telemetry.Nst.Device object each
     *         under /xyz/openbmc_project/telemetry/nst/devices/). Call
     *         once, after SharedMemoryManager::initTALNamespace:
     *         the module drops a subscription made before it. A read-out
     *         whose identity (a terminus position text, "CPU_<n>") no
     *         terminus carries is refused; the callback runs on the event
     *         loop through nst::loopPost(). Throws when the objects or the
     *         loop poster cannot be created; the caller goes on without the
     *         read-out.
     */
    void startNstReadout()
    {
        if (nstReadoutStarted)
        {
            return;
        }
        nstReadoutStarted = true;
        publishNstParticipant();
        nstReadout->subscribe();
        nstParticipant->subscribe();
    }

    /** @brief Put the NST participant object on the bus now, before the
     *         TAL namespace init creates the module: State Stopped,
     *         Reason LibraryNotReady. A participant is never
     *         invisible to the object mapper.
     *         Creates the read-out publisher too, unsubscribed: it owns the
     *         ObjectManager that covers the participant path. Both exist
     *         after it or, when it throws, neither. Idempotent;
     *         startNstReadout calls it and then subscribes both.
     */
    void publishNstParticipant()
    {
        if (nstReadout)
        {
            return;
        }
        auto readout = std::make_unique<nst::ReadoutPublisher>(
            pldm::utils::DBusHandler::getBus(),
            [this](std::string_view identity) -> std::optional<std::string> {
                for (const auto& [tid, terminus] : termini)
                {
                    if (terminus && !identity.empty() &&
                        terminus->nstIdentity() == identity)
                    {
                        const auto name = terminus->getTerminusName();
                        return name ? std::string(*name)
                                    : "TID " + std::to_string(tid);
                    }
                }
                return std::nullopt;
            });
        // The participant object (com.nvidia.Telemetry.Nst.Participant):
        // the module's lifecycle read-out at
        // /xyz/openbmc_project/telemetry/nst/participant, Role Producer.
        // After the read-out publisher: its ObjectManager covers this path.
        auto participant = std::make_unique<nst::ParticipantPublisher>(
            pldm::utils::DBusHandler::getBus());
        nstReadout = std::move(readout);
        nstParticipant = std::move(participant);
    }
#endif

  private:
    /** @brief List of discovered termini */
    std::map<tid_t, std::shared_ptr<Terminus>> termini{};

    [[maybe_unused]] fw_update::Manager& fwUpdateManager;
    TerminusManager terminusManager;
    PlatformManager platformManager;
    SensorManager sensorManager;
    EventManager eventManager;
    [[maybe_unused]] bool verbose;
#ifdef ENABLE_NST
    /** @brief The NST read-out objects. Declared last, so destroyed first:
     *         the objects go before the termini they describe. */
    std::unique_ptr<nst::ReadoutPublisher> nstReadout;
    /** @brief The NST participant object; after nstReadout (its
     *         ObjectManager), destroyed before it. */
    std::unique_ptr<nst::ParticipantPublisher> nstParticipant;
    bool nstReadoutStarted = false;
#endif
};
} // namespace platform_mc
} // namespace pldm
