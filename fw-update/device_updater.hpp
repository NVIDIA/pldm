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
#include "component_updater.hpp"
#include "fw_update_utility.hpp"
#include "requester/handler.hpp"
#include "requester/request.hpp"

#include <phosphor-logging/lg2.hpp>
#include <sdbusplus/timer.hpp>
#include <sdeventplus/event.hpp>
#include <sdeventplus/source/event.hpp>

#include <chrono>
#include <fstream>
#include <numeric>
#include <set>
#include <string>
#include <tuple>
#include <unordered_set>

namespace pldm
{

namespace fw_update
{

/** @brief Type alias for component update status tracking
 *         Maps component index to its update completion status (true indicates
 *         successful completion, false indicates cancellation)
 */
using ComponentUpdateStatusMap = std::map<size_t, bool>;

class UpdateManagerBase;

/** @brief Polling interval for self-contained activation status check */
constexpr auto activationPollInterval = std::chrono::seconds(5);

/** @enum ActivationPollStatus
 *  Status returned by polling the self-contained activation status
 */
enum class ActivationPollStatus
{
    InProgress, // Activation is still in progress
    Success,    // Activation completed successfully
    Failed      // Activation failed
};

/** @enum Enumeration to represent the PLDM DeviceUpdater sequence in the
 * firmware update flow
 */
enum class DeviceUpdaterSequence
{
    RequestUpdate,
    PassComponentTable,
    ActivateFirmware,
    RetryRequest,
    Invalid,
    Valid,
    CancelUpdate
};

/** @class DeviceUpdaterState
 *
 *  To manage the sequence of the PLDM DeviceUpdater as part of the firmware
 * update flow.
 */
struct DeviceUpdaterState
{
    DeviceUpdaterState() :
        current(DeviceUpdaterSequence::RequestUpdate),
        prev(DeviceUpdaterSequence::Valid)
    {}

    /** @brief To get next action of the PLDM sequence as per the flow
     *
     *  @param[in] command - the current sequence in the PLDM DeviceUpdater flow
     *  @param[in] compIndex - current component index, this is applicable only
     *                         when the current action is PassComponentTable and
     *                         ApplyComplete
     *  @param[in] numComps - The number of components applicable for the FD
     *
     */
    DeviceUpdaterSequence nextState(DeviceUpdaterSequence command,
                                    size_t compIndex, size_t numComps)
    {
        if (prev == command)
        {
            error(
                "DeviceUpdater: Retry Request for command: inCmd = {COMMAND}, "
                "currentSeq ={CURRENTSEQ}, prevSeq = {PREVSEQ}",
                "COMMAND", static_cast<size_t>(command), "CURRENTSEQ",
                static_cast<size_t>(current), "PREVSEQ",
                static_cast<size_t>(prev));
            return DeviceUpdaterSequence::RetryRequest;
        }
        switch (command)
        {
            case DeviceUpdaterSequence::RequestUpdate:
            {
                prev = current;
                current = DeviceUpdaterSequence::PassComponentTable;
                break;
            }
            case DeviceUpdaterSequence::PassComponentTable:
            {
                if (compIndex < numComps)
                {
                    current = DeviceUpdaterSequence::PassComponentTable;
                }
                else
                {
                    prev = current;
                    current = DeviceUpdaterSequence::ActivateFirmware;
                }
                break;
            }
            case DeviceUpdaterSequence::ActivateFirmware:
            {
                prev = current;
                current = DeviceUpdaterSequence::Invalid;
                break;
            }
            default:
            {
                current = DeviceUpdaterSequence::Invalid;
                break;
            }
        };

        info("DeviceUpdater: prevSeq = {PREVSEQ}, command = {COMMAND},"
             " currentSeq = {CURRENTSEQ}, compIndex = {COMPINDEX},"
             " numComps = {NUMCOMPS}",
             "PREVSEQ", static_cast<size_t>(prev), "COMMAND",
             static_cast<size_t>(command), "CURRENTSEQ",
             static_cast<size_t>(current), "COMPINDEX", compIndex, "NUMCOMPS",
             numComps);
        return current;
    }

    /** @brief To validate if the command handled by the DeviceUpdater is as per
     *         the expected PLDM DeviceUpdater flow.
     *
     *  @param[in] command - Validate the current sequence of the DeviceUpdater
     * against the command received
     *
     *  @return bool - true if the command received is as expected, false if
     *          the command received is unexpected and return
     *          COMMAND_NOT_EXPECTED by the command handler
     */
    DeviceUpdaterSequence expectedState(DeviceUpdaterSequence command)
    {
        if (prev == command)
        {
            error("DeviceUpdater Retry Request for command: inCmd = {COMMAND},"
                  " currentSeq={CURRENTSEQ}, prevSeq={PREVSEQ}",
                  "COMMAND", static_cast<size_t>(command), "CURRENTSEQ",
                  static_cast<size_t>(current), "PREVSEQ",
                  static_cast<size_t>(prev));
            return DeviceUpdaterSequence::RetryRequest;
        }
        if (command != current)
        {
            error("DeviceUpdater Unexpected command: inCmd = {COMMAND}, "
                  "currentSeq = {CURRENTSEQ}",
                  "COMMAND", static_cast<size_t>(command), "CURRENTSEQ",
                  static_cast<size_t>(current));
            return DeviceUpdaterSequence::Invalid;
        }
        return DeviceUpdaterSequence::Valid;
    }

    /** @brief To set the state of the PLDM DeviceUpdater, it will be used for
     * handling exceptions in the firmware update flow and for tests
     *
     *  @param[in] state - The state to be set
     *
     *  @return DeviceUpdaterSequence - the current state of the PLDM
     * DeviceUpdater
     */
    DeviceUpdaterSequence set(DeviceUpdaterSequence state)
    {
        prev = current;
        current = state;
        return current;
    }

    DeviceUpdaterSequence current;
    DeviceUpdaterSequence prev;
};

/** @class DeviceUpdater
 *
 *  DeviceUpdater orchestrates the firmware update of the firmware device
 * and updates the UpdateManager about the status once it is complete.
 */
class DeviceUpdater
{
  public:
    DeviceUpdater() = delete;
    DeviceUpdater(const DeviceUpdater&) = delete;
    DeviceUpdater(DeviceUpdater&&) = delete;
    DeviceUpdater& operator=(const DeviceUpdater&) = delete;
    DeviceUpdater& operator=(DeviceUpdater&&) = delete;
    ~DeviceUpdater()
    {
        componentUpdaterMap.clear();
        if (deviceUpdaterHandle.has_value())
        {
            auto& [scope, rcOpt] = *deviceUpdaterHandle;
            if (!rcOpt.has_value())
            {
                return;
            }
            stdexec::sync_wait(scope.on_empty());
        }
        deviceUpdaterHandle.reset();
    }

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
     *  @param[in] downstreamJob - When set, this DeviceUpdater runs a
     *                             downstream device update job (DSP0267
     *                             §12.17) against the FDP at eid, instead of
     *                             a direct FD update. fwDeviceIDRecord must
     *                             then carry exactly one applicable
     *                             component (a downstream device reports
     *                             exactly one component).
     *  @param[in] downstreamComponentInfo - Component info of the downstream
     *                                      devices behind this FDP, keyed by
     *                                      DownstreamDeviceIndex; required
     *                                      when downstreamJob is set. Copied,
     *                                      not kept.
     */
    explicit DeviceUpdater(
        mctp_eid_t eid, const uint8_t* package, size_t packageSize,
        const FirmwareDeviceIDRecord& fwDeviceIDRecord,
        const ComponentImageInfos& compImageInfos,
        const ComponentInfo& compInfo, const ComponentIdNameMap& compIdNameInfo,
        uint32_t maxTransferSize, UpdateManagerBase* updateManager,
        std::optional<DownstreamUpdateJob> downstreamJob = std::nullopt,
        const DownstreamComponentInfo* downstreamComponentInfo = nullptr);

    /** @brief True when this DeviceUpdater runs a downstream device update
     *         job instead of a direct FD update. */
    bool isDownstreamUpdate() const noexcept
    {
        return downstreamJob.has_value();
    }

    /** @brief The downstream update job this DeviceUpdater is running.
     *
     *  @note Only valid when isDownstreamUpdate() is true.
     */
    const DownstreamUpdateJob& getDownstreamJob() const
    {
        return downstreamJob.value();
    }

    /** @brief Get the progress of updating this device as percentage
     *
     * Goes through each component for this device and calculates
     *   the percentage we are through the update process
     *
     * @return The percentage as an int [0-100], 0 is no progress, 100 is done.
     */
    uint8_t getProgress() const;

    /** @brief Start the firmware update flow for the FD
     *
     *  To start the update flow RequestUpdate command is sent to the FD.
     *
     */
    void startFwUpdateFlow();

    /** @brief Handler for RequestUpdate command response
     *
     *  The response of the RequestUpdate is processed and if the response
     *  is success, send PassComponentTable request to FD.
     *
     *  @param[in] eid - Remote MCTP endpoint
     *  @param[in] response - PLDM response message
     *  @param[in] respMsgLen - Response message length
     */
    void requestUpdate(mctp_eid_t eid, const pldm_msg* response,
                       size_t respMsgLen);

    /** @brief Handler for RequestFirmwareData request. Routes the request to
     * component updater. If component updater is not present sends command not
     * expected.
     *
     *  @param[in] request - Request message
     *  @param[in] payload_length - Request message payload length
     *  @return Response - PLDM Response message
     */
    Response requestFwData(const pldm_msg* request, size_t payloadLength);

    /** @brief Handler for TransferComplete request. Routes the request to
     * component updater. If component updater is not present sends command not
     * expected.
     *
     *  @param[in] request - Request message
     *  @param[in] payload_length - Request message payload length
     *  @return Response - PLDM Response message
     */
    Response transferComplete(const pldm_msg* request, size_t payloadLength);

    /** @brief Handler for VerifyComplete request. Routes the request to
     * component updater. If component updater is not present sends command not
     * expected.
     *
     *  @param[in] request - Request message
     *  @param[in] payload_length - Request message payload length
     *  @return Response - PLDM Response message
     */
    Response verifyComplete(const pldm_msg* request, size_t payloadLength);

    /** @brief Handler for ApplyComplete request. Routes the request to
     * component updater. If component updater is not present sends command not
     * expected.
     *
     *  @param[in] request - Request message
     *  @param[in] payload_length - Request message payload length
     *  @return Response - PLDM Response message
     */
    Response applyComplete(const pldm_msg* request, size_t payloadLength);

    /** @brief Notify that a FW update response was sent (or failed).
     *         Delegates to the active ComponentUpdater.
     *
     *  @param[in] success - true if sendMsg succeeded
     */
    void onResponseSendComplete(bool success);

    /**
     * @brief update component update completion
     *
     * @param[in] compIndex - component index
     * @param[in] compStatus - component status
     */
    exec::task<int> updateComponentCompletion(
        const size_t compIndex, const ComponentUpdateStatus compStatus);

    /** @brief FirmwareDeviceIDRecord in the fw update package that matches this
     *         firmware device
     */
    const FirmwareDeviceIDRecord& fwDeviceIDRecord;

    /** @brief PLDM UA state machine
     */
    struct DeviceUpdaterState deviceUpdaterState;

    /** @brief Accumulate component activation modifications from ApplyComplete
     *         responses
     *
     *  When the response leaves the self-contained method out and the
     *  self-contained ActivateFirmware goes out anyway, because Immediate
     *  asks for ISSU, the component is reported in the task.
     *
     *  @param[in] componentIndex - Index of the component whose
     *                              ApplyComplete response this is
     *  @param[in] compActivationModification - Activation modification from
     *                                          ApplyComplete response
     */
    void accumulateActivationModifications(
        size_t componentIndex, bitfield16_t compActivationModification);

    /** @brief Activation methods to report in a component's AwaitToActivate
     *
     *  @param[in] compIndex - Index into the applicable components
     *  @return The accumulated 0x01 overrides, else the component's advertised
     *          methods; never Self-Contained
     */
    bitfield16_t awaitToActivateMethods(size_t compIndex) const;

    /** @brief Check whether timeout-driven cancellation has made the device
     *         update terminal.
     *
     *  Once set, the normal component update flow must not continue.
     */
    bool isTimeoutCancellationRequested() const noexcept
    {
        return timeoutCancellationRequested;
    }

    /**
     * @brief Cancel firmware update due to timeout.
     *
     * Logs timeout error for pending components, stops component-level timers,
     * and sends CancelUpdate to the FD.
     */
    void handleUpdateTimeout();

    /** @brief Report each distinct UpdateComponent timeout, decode, or
     * completion diagnostic once during this device update. Component
     * failures are reported separately by ComponentUpdater.
     */
    void reportUpdateComponentFailure(size_t componentIndex,
                                      diagnostics::FailureStage failure,
                                      int code, std::string_view bytes = {});

  private:
    bool reportActivationFailure(NvidiaUpdateMessage message,
                                 const std::string& detail);

    void reportCommandFailure(pldm_firmware_update_commands command,
                              diagnostics::FailureStage failure, int code,
                              std::string_view bytes = {});

    void reportActivateFirmwareRequestFailure(bool statusLogged, int rc);

    /** @brief Component activation method modifications from ApplyComplete
     * responses */
    bitfield16_t componentActivationModifications{0};

    /** @brief coroutine handle of discoverTerminusTask */
    std::optional<std::pair<exec::async_scope, std::optional<int>>>
        deviceUpdaterHandle{};
    /** @brief True once timeout handling has made the device update terminal.
     */
    bool timeoutCancellationRequested = false;

    /**
     * @brief device update handler
     *
     */
    void deviceUpdaterHandler();

    /**
     * @brief start device updater coroutine
     *
     * @return exec::task<int>
     */
    exec::task<int> startDeviceUpdate();

    /**
     * @brief send request update
     *
     * @param[in] retryCount - retry count for decode failures
     * @return exec::task<int>
     */
    exec::task<int> sendRequestUpdate(uint8_t retryCount = 0);

    /** @brief Send RequestDownstreamDeviceUpdate command request (DSP0267
     *         §12.17), the downstream counterpart of sendRequestUpdate().
     *
     *  @param[in] retryCount - retry count for decode failures
     *  @return exec::task<int>
     */
    exec::task<int> sendRequestDownstreamDeviceUpdate(uint8_t retryCount = 0);

    /**
     * @brief process RequestDownstreamDeviceUpdate response
     *
     * @param[in] eid - mctp end point
     * @param[in] response - pldm response
     * @param[in] respMsgLen - response length
     * @param[in] retryCount - retry count for decode failures
     * @return exec::task<int>
     */
    exec::task<int> processRequestDownstreamDeviceUpdateResponse(
        mctp_eid_t eid, const pldm_msg* response, size_t respMsgLen,
        uint8_t retryCount);

    /**
     * @brief process request update response
     *
     * @param[in] eid - mctp end point
     * @param[in] response - pldm response
     * @param[in] respMsgLen - response length
     * @param[in] retryCount - retry count for decode failures
     * @return exec::task<int>
     */
    exec::task<int> processRequestUpdateResponse(
        mctp_eid_t eid, const pldm_msg* response, size_t respMsgLen,
        uint8_t retryCount, std::span<const uint8_t> requestBytes = {});

    /** @brief Send PassComponentTable command request
     *
     *  @param[in] compOffset - component offset in compImageInfos
     *  @param[in] retryCount - retry count for decode failures
     *  @return exec::task<int>
     */
    exec::task<int> sendPassCompTableRequest(size_t offset,
                                             uint8_t retryCount = 0);

    /**
     * @brief process pass component table response
     *
     * @param[in] eid - mctp end point
     * @param[in] response - pldm response
     * @param[in] respMsgLen - response length
     * @param[in] retryCount - retry count for decode failures
     * @param[in] offset - index of the component table entry being reported
     * @return exec::task<int>
     */
    exec::task<int> processPassCompTableResponse(
        mctp_eid_t eid, const pldm_msg* response, size_t respMsgLen,
        uint8_t retryCount, size_t offset,
        std::span<const uint8_t> requestBytes = {});

    /**
     * @brief Send ActivateFirmware command request
     *
     * @param[in] retryCount - retry count for decode failures
     * @return exec::task<int>
     */
    exec::task<int> sendActivateFirmwareRequest(uint8_t retryCount = 0);

    /**
     * @brief process activate firmware response
     *
     * @param[in] eid - mctp end point
     * @param[in] response - pldm response
     * @param[in] respMsgLen - response size
     * @param[in] retryCount - retry count for decode failures
     * @return exec::task<int>
     */
    exec::task<int> processActivateFirmwareResponse(
        mctp_eid_t eid, const pldm_msg* response, size_t respMsgLen,
        uint8_t retryCount, std::span<const uint8_t> requestBytes = {});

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
    const ComponentInfo compInfo;

    /** @brief Component name info for components applicable for the FD.
     */
    const ComponentIdNameMap compIdNameInfo;

    /** @brief Maximum size in bytes of the variable payload to be requested by
     *         the FD via RequestFirmwareData command
     */
    uint32_t maxTransferSize;

    // Bounded diagnostic snapshot of RequestUpdate, PassComponentTable, and
    // ActivateFirmware request if device rejects the
    // command request with ERROR_INVALID_DATA or ERROR_INVALID_LENGTH
    std::string diagnosticRequestBytes;

    // DeviceUpdater is created for one device update, so suppression never
    // carries over to another update or another device. Preserve different
    // failure stages, codes, and packet snapshots.
    std::set<std::tuple<diagnostics::FailureStage, int, std::string>>
        reportedUpdateComponentFailures;

    /** @brief To update the status of fw update of the FD */
    UpdateManagerBase* updateManager;

    /** @brief Set iff this DeviceUpdater is running a downstream device
     *         update job rather than a direct FD update. */
    std::optional<DownstreamUpdateJob> downstreamJob;

    /** @brief Copy of the component info of the downstream devices behind
     *         this FDP, taken when the job starts; set when downstreamJob is
     *         set. The inventory manager can erase its own entry while the
     *         job runs. */
    std::optional<DownstreamComponentInfo> downstreamComponentInfo;

    /** @brief Component index is used to track the current component being
     *         updated if multiple components are applicable for the FD.
     *         It is also used to keep track of the next component in
     *         PassComponentTable
     */
    size_t componentIndex = 0;

    /** @brief Component indices whose completion has already been processed.
     *         A stale timer or duplicate detached task may re-run the
     *         completion flow for a component that already finished; without
     *         this guard that would advance componentIndex past the
     *         applicable components and index out of bounds.
     */
    std::unordered_set<size_t> completedComponentIndices;

    size_t numComponents = 0;

    /** @brief To send a PLDM request after the current command handling */
    std::unique_ptr<sdeventplus::source::Defer> pldmRequest;

    /**
     * @brief send cancel update request
     *
     */
    exec::task<int> sendCancelUpdateRequest();

    /**
     * @brief cancel update response handler
     *
     * @param[in] eid - mctp endpoint id
     * @param[in] response - cancel update response
     * @param[in] respMsgLen - response length
     */
    exec::task<int> processCancelUpdateResponse(
        mctp_eid_t eid, const pldm_msg* response, size_t respMsgLen);

    /** @brief Coroutine body for timeout-driven device cancellation.
     *
     *  This is scheduled through handleUpdateTimeout() and must only run once
     *  per device update.
     */
    exec::task<int> cancelUpdateAfterTimeout();

    /** @brief Report this device's update result to the update manager.
     *
     *  Only the first call reports, so each device update reports once. A
     *  true status carries the names of the components updated successfully.
     *
     *  @param[in] status - false when the device-level flow failed; the
     *                      reported result is also false when a component
     *                      update failed
     */
    void reportCompletion(bool status);

    /** @brief Set when a component update of this device failed */
    bool componentUpdateFailed = false;

    /** @brief Set once the result was reported to the update manager */
    bool completionReported = false;

    /** @brief List of components successfully updated */
    std::vector<ComponentName> successCompNames;

    /** @brief component updater map to hold component updater object and status
     */
    std::map<ComponentIndex, std::pair<std::unique_ptr<ComponentUpdater>, bool>>
        componentUpdaterMap;

    /** @brief Check if a component already failed during verification/update
     *
     *  @param[in] compIndex - Component index to check
     *  @return true if the component has already been marked as failed
     */
    bool isComponentFailed(size_t compIndex) const;

    /** @brief Check if all applicable components support self-contained
     * activation
     *
     *  @return true if all components support self-contained activation, false
     * otherwise
     */
    bool isLiveActivationSupported() const;

    /** @brief Whether an ApplyComplete changed the activation methods
     *         (ComponentActivationMethodsModification) and left the
     *         self-contained method out
     */
    bool applyCompleteExcludesSelfContained() const;

    /** @brief Wait for self-contained activation to complete
     *
     *  @param[in] estimatedTime - Estimated time for activation in seconds
     */
    exec::task<void> waitForSelfContainedActivation(uint16_t estimatedTime);

    /** @brief Poll the self-contained activation status
     *
     *  @param[out] failureReported - A device diagnostic was emitted, so
     * callers must not add component-failure logs.
     *
     *  @param[in] deviceOnlyDiagnostics - Use device diagnostics for immediate
     * polling failures; retain legacy reporting for timed polling.
     *
     *  @return exec::task<ActivationPollStatus> - The current activation status
     */
    exec::task<ActivationPollStatus> pollSelfContainedActivationStatus(
        bool& failureReported, bool deviceOnlyDiagnostics = false);

    /** @brief Finish a failed immediate poll without component logs on NVIDIA.
     */
    void completeImmediateActivationFailure(bool failureReported);

    /** @brief Report an immediate GetStatus failure once for the device. */
    bool reportImmediateActivationPollFailure(
        bool statusLogged, diagnostics::FailureStage stage, int rc,
        std::string_view bytes = {});

    /** @brief Decode and classify a self-contained activation status reply. */
    ActivationPollStatus processSelfContainedActivationStatusResponse(
        const pldm_msg* response, size_t respMsgLen, bool& failureReported,
        bool deviceOnlyDiagnostics);

    /** @brief Re-query firmware inventory after a successful self-contained
     *         activation so D-Bus reflects the now-running version without
     *         waiting on a full rediscovery or an aux power cycle.
     *
     *  Calls updateManager->refreshSingleEndpointCallback(eid, true), which
     *  refreshes this eid's own inventory and then its downstream devices,
     *  covering a direct FD activation and a downstream device activation
     *  (isDownstreamUpdate()) with one call.
     */
    exec::task<void> refreshInventoryAfterActivation();
};

} // namespace fw_update

} // namespace pldm
