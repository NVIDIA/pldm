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

#include "command_diagnostics.hpp"
#include "common/types.hpp"
#include "requester/handler.hpp"

#include <libpldm/firmware_update.h>

#include <phosphor-logging/lg2.hpp>
#include <sdbusplus/timer.hpp>
#include <sdeventplus/event.hpp>
#include <sdeventplus/source/event.hpp>

#include <chrono>
#include <fstream>
#include <optional>

namespace pldm
{

namespace fw_update
{

/** @enum Enumeration to represent the PLDM ComponentUpdateStatus
 */
enum class ComponentUpdateStatus
{
    UpdateFailed,
    UpdateComplete,
    UpdateSkipped
};

class UpdateManagerBase;
class DeviceUpdater;

/** @enum Enumeration to represent the PLDM ComponentUpdater sequence in the
 * firmware update flow
 */
enum class ComponentUpdaterSequence
{
    UpdateComponent,
    RequestFirmwareData,
    TransferComplete,
    VerifyComplete,
    ApplyComplete,
    CancelUpdateComponent,
    Invalid,
    RetryRequest,
    Valid
};
/** @class ComponentUpdaterState
 *
 *  To manage the sequence of the PLDM ComponentUpdater as part of the firmware
 * update flow.
 */
struct ComponentUpdaterState
{
    ComponentUpdaterState() :
        prev(ComponentUpdaterSequence::UpdateComponent),
        current(ComponentUpdaterSequence::UpdateComponent)
    {}

    /** @brief To get next action of the PLDM sequence as per the flow
     *
     *  @param[in] command - the current sequence in the PLDM ComponentUpdater
     * flow
     *
     */
    ComponentUpdaterSequence nextState(ComponentUpdaterSequence command)
    {
        switch (command)
        {
            case ComponentUpdaterSequence::UpdateComponent:
            {
                prev = current;
                current = ComponentUpdaterSequence::RequestFirmwareData;
                break;
            }
            case ComponentUpdaterSequence::RequestFirmwareData:
            {
                prev = current;
                current = ComponentUpdaterSequence::TransferComplete;
                break;
            }
            case ComponentUpdaterSequence::TransferComplete:
            {
                prev = current;
                current = ComponentUpdaterSequence::VerifyComplete;
                break;
            }
            case ComponentUpdaterSequence::VerifyComplete:
            {
                prev = current;
                current = ComponentUpdaterSequence::ApplyComplete;
                break;
            }
            case ComponentUpdaterSequence::ApplyComplete:
            {
                // Next state can be either update or activate firmware. Which
                // will be decided by device updater
                prev = ComponentUpdaterSequence::ApplyComplete;
                break;
            }
            default:
            {
                current = ComponentUpdaterSequence::Invalid;
                break;
            }
        };

        info("ComponentUpdater:prevSeq = {PREVSEQ}, command = "
             "{COMMAND}, currentSeq = {CURRENTSEQ}",
             "PREVSEQ", static_cast<size_t>(current), "COMMAND",
             static_cast<size_t>(command), "CURRENTSEQ",
             static_cast<size_t>(current));

        return current;
    }

    /** @brief To validate if the command handled by the DeviceUpdater is as per
     *         the expected PLDM ComponentUpdater flow.
     *
     *  @param[in] command - Validate the current sequence of the
     * ComponentUpdater against the command received
     *
     *  @return ComponentUpdaterSequence - retry, valid or invalid states
     */
    ComponentUpdaterSequence expectedState(ComponentUpdaterSequence command)
    {
        if ((current == ComponentUpdaterSequence::RequestFirmwareData) &&
            (command == ComponentUpdaterSequence::TransferComplete))
        {
            current = ComponentUpdaterSequence::TransferComplete;
            return ComponentUpdaterSequence::Valid;
        }
        else
        {
            if (command == prev)
            {
                error("ComponentUpdater Retry Request: inCmd = {COMMAND}, "
                      "currentSeq = {CURRENTSEQ}",
                      "COMMAND", static_cast<size_t>(command), "CURRENTSEQ",
                      static_cast<size_t>(current));
                return ComponentUpdaterSequence::RetryRequest;
            }
            if (command != current)
            {
                error("ComponentUpdater Unexpected command: inCmd = {COMMAND}, "
                      "currentSeq = {CURRENTSEQ}",
                      "COMMAND", static_cast<size_t>(command), "CURRENTSEQ",
                      static_cast<size_t>(current));
                return ComponentUpdaterSequence::Invalid;
            }
            return ComponentUpdaterSequence::Valid;
        }
    }

    /** @brief To set the state of the PLDM ComponentUpdater, it will be used
     * for handling exceptions in the firmware update flow and for tests
     *
     *  @param[in] state - The state to be set
     *
     *  @return ComponentUpdaterSequence - the current state of the PLDM
     * ComponentUpdater
     */
    ComponentUpdaterSequence set(ComponentUpdaterSequence state)
    {
        current = state;
        return current;
    }

    ComponentUpdaterSequence prev;
    ComponentUpdaterSequence current;
};

/** @class ComponentUpdater
 *
 *  ComponentUpdater orchestrates the firmware update of the firmware device
 * and updates the UpdateManager about the status once it is complete.
 */
class ComponentUpdater
{
  public:
    ComponentUpdater() = delete;
    ComponentUpdater(const ComponentUpdater&) = delete;
    ComponentUpdater(ComponentUpdater&&) = delete;
    ComponentUpdater& operator=(const ComponentUpdater&) = delete;
    ComponentUpdater& operator=(ComponentUpdater&&) = delete;
    ~ComponentUpdater() = default;

    /** @brief Constructor
     *
     *  @param[in] eid - Endpoint ID of the firmware device
     *  @param[in] package - Pointer to the firmware update package data. Must
     *                       remain valid for the lifetime of this object.
     *  @param[in] packageSize - Size in bytes of the firmware update package
     *                           data
     *  @param[in] fwDeviceIDRecord - FirmwareDeviceIDRecord in the fw update
     *                                package that matches this firmware device
     *  @param[in] compImageInfos - Component image information for all the
     *                              components in the fw update package
     *  @param[in] compInfo - Component info for the components in this FD
     *                        derived from GetFirmwareParameters response
     *  @param[in] compIdNameInfo - Component name info for components
     *                              applicable for the FD
     *  @param[in] maxTransferSize - Maximum size in bytes of the variable
     *                               payload allowed to be requested by the FD
     *  @param[in] updateManager - To update the status of fw update of the
     *                             device
     *  @param[in] deviceUpdater - To update the status of device
     *  @param[in] componentIndex - component index
     */
    explicit ComponentUpdater(
        mctp_eid_t eid, const uint8_t* package, size_t packageSize,
        const FirmwareDeviceIDRecord& fwDeviceIDRecord,
        const ComponentImageInfos& compImageInfos,
        const ComponentInfo& compInfo, const ComponentIdNameMap& compIdNameInfo,
        uint32_t maxTransferSize, UpdateManagerBase* updateManager,
        DeviceUpdater* deviceUpdater, size_t componentIndex) :
        fwDeviceIDRecord(fwDeviceIDRecord), componentUpdaterState(), eid(eid),
        package(package), packageSize(packageSize),
        compImageInfos(compImageInfos), compInfo(compInfo),
        compIdNameInfo(compIdNameInfo), maxTransferSize(maxTransferSize),
        updateManager(updateManager), deviceUpdater(deviceUpdater),
        componentIndex(componentIndex), reqFwDataTimer(nullptr),
        completeCommandsTimeoutTimer(nullptr)
    {}

    /**
     * @brief start component updater
     *
     * @return exec::task<int>
     */
    exec::task<int> startComponentUpdater();

    /** @brief Send UpdateComponent command request
     *
     *  @param[in] compOffset - component offset in compImageInfos
     *  @param[in] retryCount - retry count for decode failures
     *  @return exec::task<int>
     */
    exec::task<int> sendUpdateComponentRequest(size_t offset,
                                               uint8_t retryCount = 0);

    /** @brief Handler for UpdateComponent command response
     *
     *  The response of the UpdateComponent is processed and will wait for
     *  FD to request the firmware data.
     *
     *  @param[in] eid - Remote MCTP endpoint
     *  @param[in] response - PLDM response message
     *  @param[in] respMsgLen - Response message length
     *  @param[in] retryCount - retry count for decode failures
     */
    exec::task<int> processUpdateComponentResponse(
        mctp_eid_t eid, const pldm_msg* response, size_t respMsgLen,
        uint8_t retryCount, std::span<const uint8_t> requestBytes = {});

    /** @brief Handler for RequestFirmwareData request
     *
     *  @param[in] request - Request message
     *  @param[in] payload_length - Request message payload length
     *  @return Response - PLDM Response message
     */
    Response requestFwData(const pldm_msg* request, size_t payloadLength);

    /** @brief Handler for TransferComplete request
     *
     *  @param[in] request - Request message
     *  @param[in] payload_length - Request message payload length
     *  @return Response - PLDM Response message
     */
    Response transferComplete(const pldm_msg* request, size_t payloadLength);

    /** @brief Handler for VerifyComplete request
     *
     *  @param[in] request - Request message
     *  @param[in] payload_length - Request message payload length
     *  @return Response - PLDM Response message
     */
    Response verifyComplete(const pldm_msg* request, size_t payloadLength);

    /** @brief Handler for ApplyComplete request
     *
     *  @param[in] request - Request message
     *  @param[in] payload_length - Request message payload length
     *  @return Response - PLDM Response message
     */
    Response applyComplete(const pldm_msg* request, size_t payloadLength);

    /** @brief Notification that a response was sent (or failed to send).
     *         Triggers any pending post-response action (e.g. GetStatus
     *         after ApplyComplete) only on successful send. On failure,
     *         the action is preserved for the FD's retry.
     *
     *  @param[in] success - true if sendMsg succeeded, false otherwise
     */
    void onResponseSendComplete(bool success);

    /** @brief Stop local timers and deferred follow-up work because the parent
     *         device update timed out and is being cancelled.
     */
    void stopComponentUpdateTimers();

    /**
     * @brief timeout handler for requestFirmwareData timeout (UA_T2)
     *
     */
    void createRequestFwDataTimer();

    /**
     * @brief send cancel update component request
     *
     * @return exec::task<int>
     */
    exec::task<int> sendcancelUpdateComponentRequest();
    /**
     * @brief cancel update component response handler
     *
     * @param[in] eid - mctp endpoint id
     * @param[in] response - cancel update response
     * @param[in] respMsgLen - response length
     */
    exec::task<int> processCancelUpdateComponentResponse(
        mctp_eid_t eid, const pldm_msg* response, size_t respMsgLen);

    /** @brief FirmwareDeviceIDRecord in the fw update package that matches this
     *         firmware device
     */
    const FirmwareDeviceIDRecord& fwDeviceIDRecord;

    /** @brief PLDM ComponentUpdater state machine
     */
    struct ComponentUpdaterState componentUpdaterState;

    /**
     * @brief get status command to get FD status
     *
     * @param[in] getStatusCallback - to handle post transfer, verify and apply
     * complete failures
     * @return exec::task<int>
     */
    void GetStatus(std::function<void(uint8_t)> getStatusCallback);

    /**
     * @brief send get status request coroutine
     *
     * @param[in] getStatusCallback - callback to handle the response
     * @param[in] retryCount - retry count for decode failures
     * @return exec::task<int>
     */
    exec::task<int> sendGetStatusRequest(
        std::function<void(uint8_t)> getStatusCallback, uint8_t retryCount = 0);

    /**
     * @brief process get status response
     *
     * @param[in] eid
     * @param[in] response
     * @param[in] respMsgLen
     * @param[out] currentFDState
     * @param[out] progressPercent
     * @param[in] retryCount - retry count for decode failures
     * @return exec::task<int>
     */
    exec::task<int> processGetStatusResponse(
        mctp_eid_t eid, const pldm_msg* response, size_t respMsgLen,
        uint8_t& currentFDState, uint8_t& progressPercent, uint8_t retryCount,
        std::span<const uint8_t> requestBytes = {});

    exec::task<int> sendRecvPldmMsgOverMctp(mctp_eid_t eid, Request& request,
                                            const pldm_msg** responseMsg,
                                            size_t* responseLen);

  private:
    void reportUpdateComponentFailure(diagnostics::FailureStage failure,
                                      int code, std::string_view bytes = {});

    void reportCommandFailure(pldm_firmware_update_commands command,
                              diagnostics::FailureStage failure, int code,
                              std::string_view bytes = {});

    /** @brief Endpoint ID of the firmware device */
    mctp_eid_t eid;

    /** @brief Pointer to firmware update package data */
    const uint8_t* package;

    /** @brief Size of the firmware update package data */
    size_t packageSize;

    /** @brief Component image information for all the components in the fw
     *         update package
     */
    const ComponentImageInfos& compImageInfos;

    /** @brief Component info for the components in this FD derived from
     *         GetFirmwareParameters response
     */
    const ComponentInfo& compInfo;

    /** @brief Component name info for components applicable for the FD.
     */
    [[maybe_unused]] const ComponentIdNameMap& compIdNameInfo;

    /** @brief Maximum size in bytes of the variable payload to be requested by
     *         the FD via RequestFirmwareData command
     */
    uint32_t maxTransferSize;

    // Diagnostic snapshot of UpdateComponent request if device rejects the
    // command request with ERROR_INVALID_DATA or ERROR_INVALID_LENGTH
    std::string diagnosticRequestBytes;

    /**
     *  @brief To update the status of fw update of the FD */
    UpdateManagerBase* updateManager;

    /**
     *  @brief To update the status of fw update of the component */
    DeviceUpdater* deviceUpdater;

    /** @brief Component index is used to track the current component being
     *         updated if multiple components are applicable for the FD.
     *         It is also used to keep track of the next component in
     *         PassComponentTable
     */
    size_t componentIndex = 0;

    /** @brief To send a PLDM request after the current command handling */
    std::unique_ptr<sdeventplus::source::Defer> pldmRequest;

    /**
     * @brief Timeout in seconds for the UA to cancel the component update if no
     * command is received from the FD during component image transfer stage
     *
     */
    auto static constexpr updateTimeoutSeconds = 60;
    /**
     * @brief timer to handle RequestFirmwareData timeout(UA_T2)
     *
     */
    std::unique_ptr<sdbusplus::Timer> reqFwDataTimer;

    /**
     * @brief update complete handler
     *
     * @param[in] status
     */
    void updateComponentComplete(ComponentUpdateStatus status);

    /** @brief Complete commands timeout (UA_T6) in seconds */
    auto static constexpr completeCommandsTimeoutSeconds =
        COMPLETE_COMMANDS_TIMEOUT_SECONDS;
    /**
     * @brief Complete Commands Timeout Timer handler
     *
     */
    void createCompleteCommandsTimeoutTimer();

    /** @brief Generic handler for failed status of Complete requests.
     *
     *  Handles failures from TransferComplete, VerifyComplete, and
     * ApplyComplete by logging the error, creating message registry entries,
     * and initiating cancel update component.
     *
     *  @param[in] messageId - Message registry ID (transferFailed,
     *                         verificationFailed, applyFailed)
     *  @param[in] command - PLDM command type (PLDM_TRANSFER_COMPLETE,
     *                       PLDM_VERIFY_COMPLETE, PLDM_APPLY_COMPLETE)
     *  @param[in] result - Decoded device result, or absent when decoding
     * failed
     */
    void completeFailedStatusHandler(
        const std::string& messageId, pldm_firmware_update_commands command,
        std::optional<uint8_t> result = std::nullopt);

    /** @brief Handler for the Succeeded Status of the ApplyComplete request.
     *
     *  @param[in] compVersion - Component Version
     *  @param[in] compActivationModification - Component Activation
     * Modification
     *  @return None
     */
    void applyCompleteSucceededStatusHandler(
        const std::string& compVersion,
        bitfield16_t compActivationModification);

    /**
     * @brief handle logging for request FW data
     *
     * @param[in] offset
     * @param[in] length
     */
    void handleLogging(uint32_t offset, uint32_t length);

    /**
     * @brief UA_T6 complete command timout timer
     *
     */
    std::unique_ptr<sdbusplus::Timer> completeCommandsTimeoutTimer;
    /** @brief coroutine handle of getStatusTaskHandle */
    std::optional<std::pair<exec::async_scope, std::optional<int>>>
        getStatusTaskHandle{};

    /** @brief coroutine handle of discoverTerminusTask */
    std::optional<std::pair<exec::async_scope, std::optional<int>>>
        discoverMctpTerminusTaskHandle{};

    /** @brief coroutine handle of discoverTerminusTask */
    std::optional<std::pair<exec::async_scope, std::optional<int>>>
        updateCompletionCoHandle{};
    // This is to track request FW update data state
    uint32_t nextExpectedOffset = 0;
    std::chrono::steady_clock::time_point lastRequestTime{};
    std::chrono::milliseconds totalInterRequestTime{};
    uint32_t interRequestSamples = 0;
    std::chrono::milliseconds totalInterRequestTimeGlobal{};
    uint32_t interRequestSamplesGlobal = 0;
    uint32_t lastOffsetRequested = UINT32_MAX;

    uint32_t lastAvgPrintedMBIndex = 0;

    /** @brief Start time of the component update for timing measurement */
    std::chrono::steady_clock::time_point componentUpdateStartTime{};

    /** @brief Stored post-response action for ApplyComplete.
     *         Triggered by onResponseSendComplete() after the response is
     *         confirmed sent. Cleared on send failure; the FD retry will
     *         go through applyComplete() again and set a fresh action. */
    std::function<void()> pendingPostResponseAction;

    /** @brief Log component update duration to message registry
     *
     *  Creates a message registry entry with the time taken to update the
     *  component. Called only on successful component update.
     */
    void logComponentUpdateDuration();
};

} // namespace fw_update

} // namespace pldm
