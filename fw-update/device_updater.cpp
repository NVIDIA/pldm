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
#include "device_updater.hpp"

#include "activation.hpp"
#include "common/sleep.hpp"
#include "error_handling.hpp"
#include "update_manager.hpp"

#include <libpldm/firmware_update.h>

#include <exec/start_detached.hpp>
#include <phosphor-logging/lg2.hpp>

#include <chrono>
#include <cmath>
#include <functional>

PHOSPHOR_LOG2_USING;

namespace pldm
{

namespace fw_update
{

DeviceUpdater::DeviceUpdater(
    mctp_eid_t eid, const uint8_t* package, size_t packageSize,
    const FirmwareDeviceIDRecord& fwDeviceIDRecord,
    const ComponentImageInfos& compImageInfos, const ComponentInfo& compInfo,
    const ComponentIdNameMap& compIdNameInfo, uint32_t maxTransferSize,
    UpdateManagerBase* updateManager,
    std::optional<DownstreamUpdateJob> downstreamJob,
    const DownstreamComponentInfo* downstreamComponentInfo) :
    fwDeviceIDRecord(fwDeviceIDRecord), deviceUpdaterState(), eid(eid),
    package(package), packageSize(packageSize), compImageInfos(compImageInfos),
    compInfo(compInfo), compIdNameInfo(compIdNameInfo),
    maxTransferSize(maxTransferSize), updateManager(updateManager),
    downstreamJob(downstreamJob),
    downstreamComponentInfo(downstreamComponentInfo)
{}

void DeviceUpdater::startFwUpdateFlow()
{
    pldmRequest = std::make_unique<sdeventplus::source::Defer>(
        updateManager->event,
        std::bind(&DeviceUpdater::deviceUpdaterHandler, this));
}

void DeviceUpdater::deviceUpdaterHandler()
{
    if (deviceUpdaterHandle.has_value())
    {
        auto& [scope, rcOpt] = *deviceUpdaterHandle;
        if (!rcOpt.has_value())
        {
            error("Update already in progress.");
            return;
        }
        stdexec::sync_wait(scope.on_empty());
        deviceUpdaterHandle.reset();
    }
    auto& [scope, rcOpt] = deviceUpdaterHandle.emplace();
    exec::start_detached(
        stdexec::on(stdexec::inline_scheduler{},
                    startDeviceUpdate() |
                        stdexec::then([&](int rc) { rcOpt.emplace(rc); })));
}

exec::task<int> DeviceUpdater::startDeviceUpdate()
{
    const auto& applicableComponents =
        std::get<ApplicableComponents>(fwDeviceIDRecord);
    size_t numComponents = applicableComponents.size();
    int rc = 0;
    if (isDownstreamUpdate())
    {
        rc = co_await sendRequestDownstreamDeviceUpdate();
        if (rc)
        {
            error("Error while sending RequestDownstreamDeviceUpdate.");
            updateManager->updateDeviceCompletion(eid, false);
            co_return PLDM_ERROR;
        }
    }
    else
    {
        rc = co_await sendRequestUpdate();
        if (rc)
        {
            error("Error while sending RequestUpdate.");
            updateManager->updateDeviceCompletion(eid, false);
            co_return PLDM_ERROR;
        }
    }
    for (size_t compIndex = 0; compIndex < numComponents; compIndex++)
    {
        rc = co_await sendPassCompTableRequest(compIndex);
        if (rc)
        {
            error("Error while sending PassComponentTable.");
            auto cancelRc = co_await sendCancelUpdateRequest();
            if (cancelRc)
            {
                error("Error while sending CancelUpdate.");
            }
            updateManager->updateDeviceCompletion(eid, false);
            co_return PLDM_ERROR;
        }
    }
    std::unique_ptr<ComponentUpdater> compUpdater =
        std::make_unique<ComponentUpdater>(
            eid, package, packageSize, fwDeviceIDRecord, compImageInfos,
            compInfo, compIdNameInfo, maxTransferSize, updateManager, this,
            componentIndex);
    componentUpdaterMap.emplace(componentIndex,
                                std::make_pair(std::move(compUpdater), false));
    rc = co_await componentUpdaterMap[componentIndex]
             .first->startComponentUpdater();
    if (rc)
    {
        error("Error while initiating component updater for "
              "ComponentIndex={COMPONENTINDEX}.",
              "COMPONENTINDEX", componentIndex);
        co_return PLDM_ERROR;
    }
    co_return PLDM_SUCCESS;
}

uint8_t DeviceUpdater::getProgress() const
{
    if (componentUpdaterMap.empty())
    {
        return 0;
    }
    const auto& applicableComponents =
        std::get<ApplicableComponents>(fwDeviceIDRecord);
    size_t total = applicableComponents.size();
    if (total == 0)
    {
        return 0;
    }
    size_t completed = 0;
    for (const auto& [idx, updater] : componentUpdaterMap)
    {
        if (updater.second)
        {
            completed++;
        }
    }
    return static_cast<uint8_t>((completed * 100) / total);
}

bool DeviceUpdater::reportActivationFailure(NvidiaUpdateMessage message,
                                            const std::string& detail)
{
    const auto& components = std::get<ApplicableComponents>(fwDeviceIDRecord);
    for (size_t index = 0; index < components.size(); ++index)
    {
        if (isComponentFailed(index))
        {
            continue;
        }
        const auto device = updateManager->getDeviceName(eid);
        logFirmwareUpdateMessage(message, {.device = device, .reason = detail});
        return getNvidiaUpdateMessageDefinition(message).has_value();
    }
    return false;
}

void DeviceUpdater::reportCommandFailure(pldm_firmware_update_commands command,
                                         diagnostics::FailureStage failure,
                                         int code, std::string_view bytes)
{
    const auto& components = std::get<ApplicableComponents>(fwDeviceIDRecord);
    for (size_t index = 0; index < components.size(); ++index)
    {
        if ((command == PLDM_ACTIVATE_FIRMWARE || command == PLDM_GET_STATUS) &&
            isComponentFailed(index))
        {
            continue;
        }
        updateManager->reportCommandFailure(eid, fwDeviceIDRecord, index,
                                            command, failure, code, bytes);
        break;
    }
}

void DeviceUpdater::reportUpdateComponentFailure(
    size_t index, diagnostics::FailureStage failure, int code,
    std::string_view bytes)
{
    if (!reportedUpdateComponentFailures.emplace(failure, code, bytes).second)
    {
        return;
    }
    updateManager->reportCommandFailure(eid, fwDeviceIDRecord, index,
                                        PLDM_UPDATE_COMPONENT, failure, code,
                                        bytes);
}

exec::task<int> DeviceUpdater::sendRequestUpdate(uint8_t retryCount)
{
    auto instanceIdResult = updateManager->instanceIdDb.next(eid);
    if (!instanceIdResult)
    {
        throw pldm::InstanceIdError(instanceIdResult.error());
    }
    auto instanceId = instanceIdResult.value();
    // NumberOfComponents
    const auto& applicableComponents =
        std::get<ApplicableComponents>(fwDeviceIDRecord);
    numComponents = applicableComponents.size();
    // PackageDataLength
    const auto& fwDevicePkgData =
        std::get<FirmwareDevicePackageData>(fwDeviceIDRecord);
    // ComponentImageSetVersionString
    const auto& compImageSetVersion =
        std::get<ComponentImageSetVersion>(fwDeviceIDRecord);
    variable_field compImgSetVerStrInfo{};
    compImgSetVerStrInfo.ptr =
        reinterpret_cast<const uint8_t*>(compImageSetVersion.data());
    compImgSetVerStrInfo.length =
        static_cast<uint8_t>(compImageSetVersion.size());

    Request request(
        sizeof(pldm_msg_hdr) + sizeof(struct pldm_request_update_req) +
        compImgSetVerStrInfo.length);
    auto requestMsg = new (request.data()) pldm_msg;
    const pldm_msg* response = nullptr;
    size_t respMsgLen = 0;

    auto rc = encode_request_update_req(
        instanceId, maxTransferSize, applicableComponents.size(),
        PLDM_FWUP_MIN_OUTSTANDING_REQ, fwDevicePkgData.size(),
        PLDM_STR_TYPE_ASCII, compImgSetVerStrInfo.length, &compImgSetVerStrInfo,
        requestMsg,
        sizeof(struct pldm_request_update_req) + compImgSetVerStrInfo.length);
    if (rc)
    {
        reportCommandFailure(PLDM_REQUEST_UPDATE,
                             diagnostics::FailureStage::encoding, rc);
        updateManager->instanceIdDb.free(eid, instanceId);
        error("encode_request_update_req failed, EID={EID}, RC={RC}", "EID",
              eid, "RC", rc);
        deviceUpdaterState.set(DeviceUpdaterSequence::Invalid);
        co_return rc;
    }

    printBuffer(pldm::utils::Tx, request,
                ("Send RequestUpdate for EID=" + std::to_string(eid)));
    // RequestUpdate is a BMC request. The transport takes ownership of it,
    // so retain the bytes in case the completion code is INVALID_DATA or
    // INVALID_LENGTH and diagnosticRequestBytes must be populated.
    const Request requestBytes(request);
    rc = co_await sendRecvPldmMsgOverMctp(updateManager->handler, eid, request,
                                          &response, &respMsgLen);
    if (rc)
    {
        error("Failed to send request update for endpoint ID '{EID}', response "
              "code '{RC}'",
              "EID", eid, "RC", rc);

        if (rc == PLDM_REQUESTER_MCTP_TRANSPORT_ERROR)
        {
            handleTransportError(updateManager->handler, eid, "RequestUpdate");
        }
        else
        {
            bool logged = queryDeviceStatusAndLog(eid);
            if (!logged && rc == PLDM_ERROR_NOT_READY)
            {
                reportCommandFailure(PLDM_REQUEST_UPDATE,
                                     diagnostics::FailureStage::timeout, rc);
#ifndef OEM_NVIDIA
                for (size_t compIndex = 0;
                     compIndex < applicableComponents.size(); compIndex++)
                {
                    auto [messageStatus, oemMessageId, oemMessageError,
                          oemResolution] =
                        getOemMessage(PLDM_REQUEST_UPDATE, PLDM_FWUP_TIME_OUT);
                    if (messageStatus)
                    {
                        updateManager->createMessageRegistryResourceErrors(
                            eid, fwDeviceIDRecord, compIndex, oemMessageId,
                            oemMessageError, oemResolution);
                    }
                }
#endif
            }
        }
        deviceUpdaterState.set(DeviceUpdaterSequence::Invalid);
        co_return rc;
    }
    rc = co_await processRequestUpdateResponse(eid, response, respMsgLen,
                                               retryCount, requestBytes);
    if (rc == PLDM_ERROR_INVALID_DATA && retryCount < maxDecodeFailureRetries)
    {
        warning(
            "Decode failure for RequestUpdate, retry {RETRY} of {MAX}, EID={EID}",
            "RETRY", retryCount + 1, "MAX", maxDecodeFailureRetries, "EID",
            eid);
        co_return co_await sendRequestUpdate(retryCount + 1);
    }
    if (rc)
    {
        error("Error while processing RequestUpdateResponse");
    }
    co_return rc;
}

exec::task<int> DeviceUpdater::processRequestUpdateResponse(
    mctp_eid_t eid, const pldm_msg* response, size_t respMsgLen,
    uint8_t retryCount, std::span<const uint8_t> requestBytes)
{
    printBuffer(pldm::utils::Rx, response, respMsgLen,
                ("Received requestUpdate Response from EID=" +
                 std::to_string(eid)));

    uint8_t completionCode = 0;
    uint16_t fdMetaDataLen = 0;
    uint8_t fdWillSendPkgData = 0;

    auto rc = decode_request_update_resp(response, respMsgLen, &completionCode,
                                         &fdMetaDataLen, &fdWillSendPkgData);
    if (rc)
    {
        if (retryCount >= maxDecodeFailureRetries)
        {
            reportCommandFailure(
                PLDM_REQUEST_UPDATE, diagnostics::FailureStage::decoding, rc,
                diagnostics::packetBytes(response, respMsgLen));
#ifndef OEM_NVIDIA
            const auto& applicableComponents =
                std::get<ApplicableComponents>(fwDeviceIDRecord);
            for (size_t compIndex = 0; compIndex < applicableComponents.size();
                 compIndex++)
            {
                auto [messageStatus, oemMessageId, oemMessageError,
                      oemResolution] =
                    getOemMessage(PLDM_REQUEST_UPDATE, PLDM_ERROR);
                if (messageStatus)
                {
                    updateManager->createMessageRegistryResourceErrors(
                        eid, fwDeviceIDRecord, compIndex, oemMessageId,
                        oemMessageError, oemResolution);
                }
            }
#endif
            error(
                "Failed to decode request update response for endpoint ID '{EID}', "
                "response code '{RC}'",
                "EID", eid, "RC", rc);
            updateManager->updateDeviceCompletion(eid, false);
            deviceUpdaterState.set(DeviceUpdaterSequence::Invalid);
        }
        co_return PLDM_ERROR_INVALID_DATA;
    }
    if (completionCode)
    {
        if (completionCode == PLDM_ERROR_INVALID_DATA ||
            completionCode == PLDM_ERROR_INVALID_LENGTH)
        {
            diagnosticRequestBytes = diagnostics::packetBytes(requestBytes);
        }
        else
        {
            diagnosticRequestBytes.clear();
        }
        reportCommandFailure(PLDM_REQUEST_UPDATE,
                             diagnostics::FailureStage::completion,
                             completionCode, diagnosticRequestBytes);
#ifndef OEM_NVIDIA
        const auto& applicableComponents =
            std::get<ApplicableComponents>(fwDeviceIDRecord);
        for (size_t compIndex = 0; compIndex < applicableComponents.size();
             compIndex++)
        {
            updateManager->createMessageRegistry(
                eid, fwDeviceIDRecord, compIndex, transferFailed, "",
                PLDM_REQUEST_UPDATE, completionCode);
        }
#endif
        error("Failure in request update response for endpoint ID '{EID}', "
              "completion code '{CC}'",
              "EID", eid, "CC", completionCode);
        updateManager->updateDeviceCompletion(eid, false);
        deviceUpdaterState.set(DeviceUpdaterSequence::Invalid);
        co_return PLDM_ERROR;
    }

    deviceUpdaterState.nextState(deviceUpdaterState.current, componentIndex,
                                 numComponents);
    co_return PLDM_SUCCESS;
}

exec::task<int> DeviceUpdater::sendRequestDownstreamDeviceUpdate(
    uint8_t retryCount)
{
    auto instanceIdResult = updateManager->instanceIdDb.next(eid);
    if (!instanceIdResult)
    {
        throw pldm::InstanceIdError(instanceIdResult.error());
    }
    auto instanceId = instanceIdResult.value();
    numComponents = std::get<ApplicableComponents>(fwDeviceIDRecord).size();
    const auto& fwDevicePkgData =
        std::get<FirmwareDevicePackageData>(fwDeviceIDRecord);

    pldm_request_downstream_device_update_req reqData{};
    reqData.maximum_downstream_device_transfer_size = maxTransferSize;
    reqData.maximum_outstanding_transfer_requests =
        PLDM_FWUP_MIN_OUTSTANDING_REQ;
    reqData.downstream_device_package_data_length =
        static_cast<uint16_t>(fwDevicePkgData.size());

    Request request(
        sizeof(pldm_msg_hdr) + PLDM_DOWNSTREAM_DEVICE_UPDATE_REQUEST_BYTES);
    auto requestMsg = new (request.data()) pldm_msg;
    const pldm_msg* response = nullptr;
    size_t respMsgLen = 0;
    size_t payloadLength = PLDM_DOWNSTREAM_DEVICE_UPDATE_REQUEST_BYTES;

    auto rc = encode_request_downstream_device_update_req(
        instanceId, &reqData, requestMsg, &payloadLength);
    if (rc)
    {
        updateManager->instanceIdDb.free(eid, instanceId);
        error(
            "encode_request_downstream_device_update_req failed, EID={EID}, RC={RC}",
            "EID", eid, "RC", rc);
        deviceUpdaterState.set(DeviceUpdaterSequence::Invalid);
        co_return PLDM_ERROR;
    }

    printBuffer(pldm::utils::Tx, request,
                ("Send RequestDownstreamDeviceUpdate for EID=" +
                 std::to_string(eid)));
    rc = co_await sendRecvPldmMsgOverMctp(updateManager->handler, eid, request,
                                          &response, &respMsgLen);
    if (rc)
    {
        error(
            "Failed to send RequestDownstreamDeviceUpdate for endpoint ID '{EID}', response code '{RC}'",
            "EID", eid, "RC", rc);

        if (rc == PLDM_REQUESTER_MCTP_TRANSPORT_ERROR)
        {
            handleTransportError(updateManager->handler, eid,
                                 "RequestDownstreamDeviceUpdate");
        }
        else
        {
            queryDeviceStatusAndLog(eid);
        }
        deviceUpdaterState.set(DeviceUpdaterSequence::Invalid);
        co_return rc;
    }
    rc = co_await processRequestDownstreamDeviceUpdateResponse(
        eid, response, respMsgLen, retryCount);
    if (rc == PLDM_ERROR_INVALID_DATA && retryCount < maxDecodeFailureRetries)
    {
        warning(
            "Decode failure for RequestDownstreamDeviceUpdate, retry {RETRY} of {MAX}, EID={EID}",
            "RETRY", retryCount + 1, "MAX", maxDecodeFailureRetries, "EID",
            eid);
        co_return co_await sendRequestDownstreamDeviceUpdate(retryCount + 1);
    }
    if (rc)
    {
        error("Error while processing RequestDownstreamDeviceUpdate response");
    }
    co_return rc;
}

exec::task<int> DeviceUpdater::processRequestDownstreamDeviceUpdateResponse(
    mctp_eid_t eid, const pldm_msg* response, size_t respMsgLen,
    uint8_t retryCount)
{
    printBuffer(pldm::utils::Rx, response, respMsgLen,
                ("Received RequestDownstreamDeviceUpdate Response from EID=" +
                 std::to_string(eid)));

    pldm_request_downstream_device_update_resp respData{};
    auto rc = decode_request_downstream_device_update_resp(
        response, respMsgLen, &respData);
    if (rc)
    {
        if (retryCount >= maxDecodeFailureRetries)
        {
            error(
                "Failed to decode RequestDownstreamDeviceUpdate response for endpoint ID '{EID}', response code '{RC}'",
                "EID", eid, "RC", rc);
            deviceUpdaterState.set(DeviceUpdaterSequence::Invalid);
        }
        co_return PLDM_ERROR_INVALID_DATA;
    }
    if (respData.completion_code)
    {
        const auto& applicableComponents =
            std::get<ApplicableComponents>(fwDeviceIDRecord);
        for (size_t compIndex = 0; compIndex < applicableComponents.size();
             compIndex++)
        {
            updateManager->createMessageRegistry(
                eid, fwDeviceIDRecord, compIndex, transferFailed, "",
                PLDM_REQUEST_DOWNSTREAM_DEVICE_UPDATE,
                respData.completion_code);
        }
        error(
            "Failure in RequestDownstreamDeviceUpdate response for endpoint ID '{EID}', completion code '{CC}'",
            "EID", eid, "CC", respData.completion_code);
        deviceUpdaterState.set(DeviceUpdaterSequence::Invalid);
        co_return PLDM_ERROR;
    }

    deviceUpdaterState.nextState(deviceUpdaterState.current, componentIndex,
                                 numComponents);
    co_return PLDM_SUCCESS;
}

exec::task<int> DeviceUpdater::sendPassCompTableRequest(size_t offset,
                                                        uint8_t retryCount)
{
    pldmRequest.reset();

    auto instanceIdResult = updateManager->instanceIdDb.next(eid);
    if (!instanceIdResult)
    {
        throw pldm::InstanceIdError(instanceIdResult.error());
    }
    auto instanceId = instanceIdResult.value();

    const auto& applicableComponents =
        std::get<ApplicableComponents>(fwDeviceIDRecord);
    uint8_t transferFlag = 0;
    const pldm_msg* response = nullptr;
    size_t respMsgLen = 0;
    if (applicableComponents.size() == 1)
    {
        transferFlag = PLDM_START_AND_END;
    }
    else if (offset == 0)
    {
        transferFlag = PLDM_START;
    }
    else if (offset == applicableComponents.size() - 1)
    {
        transferFlag = PLDM_END;
    }
    else
    {
        transferFlag = PLDM_MIDDLE;
    }
    const auto& comp = compImageInfos[applicableComponents[offset]];
    CompClassification compClassification{};
    CompIdentifier compIdentifier{};
    CompClassificationIndex compClassificationIndex{};
    if (isDownstreamUpdate())
    {
        // DSP0267 Table 15: when ComponentClassification is the reserved
        // downstream-device value, ComponentIdentifier and
        // ComponentClassificationIndex are redefined as the
        // DownstreamDeviceIndex and the single-device (0x00) /
        // all-matching-devices (0xFF) selector, respectively.
        const auto& job = getDownstreamJob();
        compClassification = PLDM_COMP_DOWNSTREAM_DEVICE;
        compIdentifier = job.deviceIndex;
        compClassificationIndex =
            static_cast<CompClassificationIndex>(job.mode);
    }
    else
    {
        const auto compKey = getCompKey(comp);
        compClassification = compKey.first;
        compIdentifier = compKey.second;
        if (compInfo.contains(compKey))
        {
            auto search = compInfo.find(compKey);
            compClassificationIndex = std::get<0>(search->second);
        }
        else
        {
            updateManager->instanceIdDb.free(eid, instanceId);
            error(
                "Failed to find component classification '{CLASSIFICATION}' and "
                "identifier '{IDENTIFIER}'",
                "CLASSIFICATION", compClassification, "IDENTIFIER",
                compIdentifier);
            auto errorMsg =
                "The component information in the firmware package does "
                "not match with the device";
            auto resolution =
                "Verify the FW package has devices that are listed in "
                "the Redfish FW Inventory.";
            updateManager->createMessageRegistryResourceErrors(
                eid, fwDeviceIDRecord, offset, resourceErrorDetected, errorMsg,
                resolution);
            deviceUpdaterState.set(DeviceUpdaterSequence::Invalid);
            co_return PLDM_ERROR;
        }
    }
    CompComparisonStamp compComparisonStamp = std::get<static_cast<size_t>(
        ComponentImageInfoPos::CompComparisonStampPos)>(comp);
    const auto& compVersion =
        std::get<static_cast<size_t>(ComponentImageInfoPos::CompVersionPos)>(
            comp);
    variable_field compVerStrInfo{};
    compVerStrInfo.ptr = reinterpret_cast<const uint8_t*>(compVersion.data());
    compVerStrInfo.length = static_cast<uint8_t>(compVersion.size());

    Request request(
        sizeof(pldm_msg_hdr) + sizeof(struct pldm_pass_component_table_req) +
        compVerStrInfo.length);
    auto requestMsg = new (request.data()) pldm_msg;
    auto rc = encode_pass_component_table_req(
        instanceId, transferFlag, compClassification, compIdentifier,
        compClassificationIndex, compComparisonStamp, PLDM_STR_TYPE_ASCII,
        compVerStrInfo.length, &compVerStrInfo, requestMsg,
        sizeof(pldm_pass_component_table_req) + compVerStrInfo.length);
    if (rc)
    {
        updateManager->reportCommandFailure(
            eid, fwDeviceIDRecord, offset, PLDM_PASS_COMPONENT_TABLE,
            diagnostics::FailureStage::encoding, rc);
        updateManager->instanceIdDb.free(eid, instanceId);
        error(
            "Failed to encode pass component table req for endpoint ID '{EID}', "
            "response code '{RC}'",
            "EID", eid, "RC", rc);
        deviceUpdaterState.set(DeviceUpdaterSequence::Invalid);
        co_return rc;
    }

    printBuffer(pldm::utils::Tx, request,
                ("Send PassCompTable for EID=" + std::to_string(eid) +
                 " ,ComponentIndex=" + std::to_string(offset)));

    // PassComponentTable is a BMC request. The transport takes ownership of
    // it, so retain the bytes in case the completion code is INVALID_DATA or
    // INVALID_LENGTH and diagnosticRequestBytes must be populated.
    const Request requestBytes(request);
    rc = co_await sendRecvPldmMsgOverMctp(updateManager->handler, eid, request,
                                          &response, &respMsgLen);
    if (rc)
    {
        error("Error while sending mctp request for PassCompTable.");

        if (rc == PLDM_REQUESTER_MCTP_TRANSPORT_ERROR)
        {
            handleTransportError(updateManager->handler, eid,
                                 "PassComponentTable");
        }
        else
        {
            bool logged = queryDeviceStatusAndLog(eid);
            if (!logged && rc == PLDM_ERROR_NOT_READY)
            {
                updateManager->reportCommandFailure(
                    eid, fwDeviceIDRecord, offset, PLDM_PASS_COMPONENT_TABLE,
                    diagnostics::FailureStage::timeout, rc);
                if (!getNvidiaUpdateMessageDefinition(
                        NvidiaUpdateMessage::pldmCommandResponseTimedOut))
                {
                    auto [messageStatus, oemMessageId, oemMessageError,
                          oemResolution] =
                        getOemMessage(PLDM_PASS_COMPONENT_TABLE,
                                      PLDM_FWUP_TIME_OUT);
                    if (messageStatus)
                    {
                        updateManager->createMessageRegistryResourceErrors(
                            eid, fwDeviceIDRecord, offset, oemMessageId,
                            oemMessageError, oemResolution);
                    }
                }
            }
        }
        co_return rc;
    }

    rc = co_await processPassCompTableResponse(
        eid, response, respMsgLen, retryCount, offset, requestBytes);
    if (rc == PLDM_ERROR_INVALID_DATA && retryCount < maxDecodeFailureRetries)
    {
        warning(
            "Decode failure for PassCompTable, retry {RETRY} of {MAX}, EID={EID}",
            "RETRY", retryCount + 1, "MAX", maxDecodeFailureRetries, "EID",
            eid);
        co_return co_await sendPassCompTableRequest(offset, retryCount + 1);
    }
    if (rc)
    {
        error("Failed to send pass component table request for endpoint ID "
              "'{EID}', response code '{RC}'",
              "EID", eid, "RC", rc);
    }
    co_return rc;
}

exec::task<int> DeviceUpdater::processPassCompTableResponse(
    mctp_eid_t eid, const pldm_msg* response, size_t respMsgLen,
    uint8_t retryCount, size_t offset, std::span<const uint8_t> requestBytes)
{
    printBuffer(
        pldm::utils::Rx, response, respMsgLen,
        ("Received Response for PassCompTable from EID=" + std::to_string(eid) +
         " ,ComponentIndex=" + std::to_string(offset)));

    uint8_t completionCode = 0;
    uint8_t compResponse = 0;
    uint8_t compResponseCode = 0;

    auto rc =
        decode_pass_component_table_resp(response, respMsgLen, &completionCode,
                                         &compResponse, &compResponseCode);
    if (rc)
    {
        if (retryCount >= maxDecodeFailureRetries)
        {
            updateManager->reportCommandFailure(
                eid, fwDeviceIDRecord, offset, PLDM_PASS_COMPONENT_TABLE,
                diagnostics::FailureStage::decoding, rc,
                diagnostics::packetBytes(response, respMsgLen));
            if (!getNvidiaUpdateMessageDefinition(
                    NvidiaUpdateMessage::pldmCommandDecodingFailed))
            {
                const auto& applicableComponents =
                    std::get<ApplicableComponents>(fwDeviceIDRecord);
                for (size_t compIndex = 0;
                     compIndex < applicableComponents.size(); compIndex++)
                {
                    auto [messageStatus, oemMessageId, oemMessageError,
                          oemResolution] =
                        getOemMessage(PLDM_PASS_COMPONENT_TABLE, PLDM_ERROR);
                    if (messageStatus)
                    {
                        updateManager->createMessageRegistryResourceErrors(
                            eid, fwDeviceIDRecord, compIndex, oemMessageId,
                            oemMessageError, oemResolution);
                    }
                }
            }
            error(
                "Failed to decode pass component table response for endpoint ID "
                "'{EID}', response code '{RC}'",
                "EID", eid, "RC", rc);
            updateManager->updateDeviceCompletion(eid, false);
            deviceUpdaterState.set(DeviceUpdaterSequence::Invalid);
        }
        co_return PLDM_ERROR_INVALID_DATA;
    }
    if (completionCode)
    {
        if (completionCode == PLDM_ERROR_INVALID_DATA ||
            completionCode == PLDM_ERROR_INVALID_LENGTH)
        {
            diagnosticRequestBytes = diagnostics::packetBytes(requestBytes);
        }
        else
        {
            diagnosticRequestBytes.clear();
        }
        updateManager->reportCommandFailure(
            eid, fwDeviceIDRecord, offset, PLDM_PASS_COMPONENT_TABLE,
            diagnostics::FailureStage::completion, completionCode,
            diagnosticRequestBytes);
        error(
            "Failed to pass component table response for endpoint ID '{EID}', "
            "completion code '{CC}'",
            "EID", eid, "CC", completionCode);
        if (!getNvidiaUpdateMessageDefinition(
                NvidiaUpdateMessage::pldmCommandFailed))
        {
            auto [messageStatus, oemMessageId, oemMessageError, oemResolution] =
                getOemMessage(PLDM_PASS_COMPONENT_TABLE, completionCode);
            if (messageStatus)
            {
                updateManager->createMessageRegistryResourceErrors(
                    eid, fwDeviceIDRecord, offset, oemMessageId,
                    oemMessageError, oemResolution);
            }
        }
        updateManager->updateDeviceCompletion(eid, false);
        deviceUpdaterState.set(DeviceUpdaterSequence::Invalid);
        co_return PLDM_ERROR;
    }
    if (compResponse)
    {
        updateManager->createPassComponentTableResponseMessage(
            eid, fwDeviceIDRecord, offset, compResponseCode);
        info("In PassComponentTable, componentResponse is non-zero. Component "
             "may be updateable EID={EID}, ComponentResponse={CR}, "
             "ComponentResponseCode= {CRC}",
             "EID", eid, "CR", compResponse, "CRC", compResponseCode);
    }
    deviceUpdaterState.nextState(deviceUpdaterState.current, componentIndex,
                                 numComponents);
    co_return PLDM_SUCCESS;
}

Response DeviceUpdater::requestFwData(const pldm_msg* request,
                                      size_t payloadLength)
{
    if (timeoutCancellationRequested)
    {
        return sendCommandNotExpectedResponse(request, payloadLength);
    }

    if (componentUpdaterMap.contains(componentIndex))
    {
        return componentUpdaterMap[componentIndex].first->requestFwData(
            request, payloadLength);
    }
    return sendCommandNotExpectedResponse(request, payloadLength);
}

Response DeviceUpdater::transferComplete(const pldm_msg* request,
                                         size_t payloadLength)
{
    if (timeoutCancellationRequested)
    {
        return sendCommandNotExpectedResponse(request, payloadLength);
    }

    if (componentUpdaterMap.contains(componentIndex))
    {
        return componentUpdaterMap[componentIndex].first->transferComplete(
            request, payloadLength);
    }
    return sendCommandNotExpectedResponse(request, payloadLength);
}

Response DeviceUpdater::verifyComplete(const pldm_msg* request,
                                       size_t payloadLength)
{
    if (timeoutCancellationRequested)
    {
        return sendCommandNotExpectedResponse(request, payloadLength);
    }

    if (componentUpdaterMap.contains(componentIndex))
    {
        return componentUpdaterMap[componentIndex].first->verifyComplete(
            request, payloadLength);
    }
    return sendCommandNotExpectedResponse(request, payloadLength);
}

Response DeviceUpdater::applyComplete(const pldm_msg* request,
                                      size_t payloadLength)
{
    if (timeoutCancellationRequested)
    {
        return sendCommandNotExpectedResponse(request, payloadLength);
    }

    if (componentUpdaterMap.contains(componentIndex))
    {
        return componentUpdaterMap[componentIndex].first->applyComplete(
            request, payloadLength);
    }
    return sendCommandNotExpectedResponse(request, payloadLength);
}

void DeviceUpdater::onResponseSendComplete(bool success)
{
    if (timeoutCancellationRequested)
    {
        return;
    }

    if (componentUpdaterMap.contains(componentIndex))
    {
        componentUpdaterMap[componentIndex].first->onResponseSendComplete(
            success);
    }
}

void DeviceUpdater::reportActivateFirmwareRequestFailure(bool statusLogged,
                                                         int rc)
{
#ifdef OEM_NVIDIA
    // #61: ActivateFirmware times out for the device, not each component.
    // A more-specific device-health report already explains the failure.
    if (rc == PLDM_ERROR_NOT_READY)
    {
        if (!statusLogged)
        {
            reportCommandFailure(PLDM_ACTIVATE_FIRMWARE,
                                 diagnostics::FailureStage::timeout, rc);
        }
        return;
    }
#endif
    const auto& applicableComponents =
        std::get<ApplicableComponents>(fwDeviceIDRecord);
    for (size_t compIndex = 0; compIndex < applicableComponents.size();
         compIndex++)
    {
        if (isComponentFailed(compIndex))
        {
            continue;
        }
        if (!statusLogged)
        {
            updateManager->reportCommandFailure(
                eid, fwDeviceIDRecord, compIndex, PLDM_ACTIVATE_FIRMWARE,
                diagnostics::FailureStage::timeout, rc);
            updateManager->createMessageRegistry(
                eid, fwDeviceIDRecord, compIndex, activateFailed, "",
                PLDM_ACTIVATE_FIRMWARE, PLDM_FWUP_TIME_OUT);
        }
        else
        {
            updateManager->createMessageRegistry(eid, fwDeviceIDRecord,
                                                 compIndex, activateFailed);
        }
    }
}

exec::task<int> DeviceUpdater::sendActivateFirmwareRequest(uint8_t retryCount)
{
    pldmRequest.reset();
    auto instanceIdResult = updateManager->instanceIdDb.next(eid);
    if (!instanceIdResult)
    {
        throw pldm::InstanceIdError(instanceIdResult.error());
    }
    auto instanceId = instanceIdResult.value();
    Request request(
        sizeof(pldm_msg_hdr) + sizeof(struct pldm_activate_firmware_req));
    auto requestMsg = new (request.data()) pldm_msg;
    const pldm_msg* response = nullptr;
    size_t respMsgLen = 0;

    bool useSelfContained = isLiveActivationSupported();
    uint8_t activationPolicy =
        useSelfContained ? PLDM_ACTIVATE_SELF_CONTAINED_COMPONENTS
                         : PLDM_NOT_ACTIVATE_SELF_CONTAINED_COMPONENTS;

    auto rc =
        encode_activate_firmware_req(instanceId, activationPolicy, requestMsg,
                                     sizeof(pldm_activate_firmware_req));
    if (rc)
    {
        reportCommandFailure(PLDM_ACTIVATE_FIRMWARE,
                             diagnostics::FailureStage::encoding, rc);
        updateManager->instanceIdDb.free(eid, instanceId);
        error("Failed to encode activate firmware req for endpoint ID '{EID}', "
              "response code '{RC}'",
              "EID", eid, "RC", rc);
        co_return rc;
    }

    printBuffer(pldm::utils::Tx, request,
                ("Send ActivateFirmware for EID=" + std::to_string(eid)));
    // ActivateFirmware is a BMC request. The transport takes ownership of it,
    // so retain the bytes in case the completion code is INVALID_DATA or
    // INVALID_LENGTH and diagnosticRequestBytes must be populated.
    const Request requestBytes(request);
    rc = co_await sendRecvPldmMsgOverMctp(updateManager->handler, eid, request,
                                          &response, &respMsgLen);
    if (rc)
    {
        error(
            "Error while sending mctp request for ActivateFirmware. EID={EID}",
            "EID", eid);
        if (rc == PLDM_REQUESTER_MCTP_TRANSPORT_ERROR)
        {
            handleTransportError(updateManager->handler, eid,
                                 "ActivateFirmware");
        }
        else
        {
            bool logged = queryDeviceStatusAndLog(eid);

            // Publish the cause before completion can finalize the task.
            reportActivateFirmwareRequestFailure(logged, rc);
            updateManager->updateDeviceCompletion(eid, false);
            deviceUpdaterState.set(DeviceUpdaterSequence::Invalid);
        }
        co_return rc;
    }
    rc = co_await processActivateFirmwareResponse(eid, response, respMsgLen,
                                                  retryCount, requestBytes);
    if (rc == PLDM_ERROR_INVALID_DATA && retryCount < maxDecodeFailureRetries)
    {
        warning(
            "Decode failure for ActivateFirmware, retry {RETRY} of {MAX}, EID={EID}",
            "RETRY", retryCount + 1, "MAX", maxDecodeFailureRetries, "EID",
            eid);
        co_return co_await sendActivateFirmwareRequest(retryCount + 1);
    }
    if (rc)
    {
        error(
            "Failed to send activate firmware request for endpoint ID '{EID}', "
            "response code '{RC}'",
            "EID", eid, "RC", rc);
    }
    co_return rc;
}

exec::task<int> DeviceUpdater::processActivateFirmwareResponse(
    mctp_eid_t eid, const pldm_msg* response, size_t respMsgLen,
    uint8_t retryCount, std::span<const uint8_t> requestBytes)
{
    printBuffer(pldm::utils::Rx, response, respMsgLen,
                ("Received ActivateFirmware Response from EID=" +
                 std::to_string(eid)));

    uint8_t completionCode = 0;
    uint16_t estimatedTimeForActivation = 0;

    auto rc = decode_activate_firmware_resp(
        response, respMsgLen, &completionCode, &estimatedTimeForActivation);
    if (rc)
    {
        if (retryCount >= maxDecodeFailureRetries)
        {
            reportCommandFailure(
                PLDM_ACTIVATE_FIRMWARE, diagnostics::FailureStage::decoding, rc,
                diagnostics::packetBytes(response, respMsgLen));
#ifndef OEM_NVIDIA
            const auto& applicableComponents =
                std::get<ApplicableComponents>(fwDeviceIDRecord);
            for (size_t compIndex = 0; compIndex < applicableComponents.size();
                 compIndex++)
            {
                if (isComponentFailed(compIndex))
                {
                    continue;
                }
                updateManager->createMessageRegistry(
                    eid, fwDeviceIDRecord, compIndex, activateFailed, "",
                    PLDM_ACTIVATE_FIRMWARE, PLDM_ERROR);
            }
#endif
            error("Failed to decode activate firmware response for endpoint ID "
                  "'{EID}', response code '{RC}'",
                  "EID", eid, "RC", rc);
            updateManager->updateDeviceCompletion(eid, false);
            deviceUpdaterState.set(DeviceUpdaterSequence::Invalid);
        }
        co_return PLDM_ERROR_INVALID_DATA;
    }
    // On receiving ActivateFirmware response success/failure make the UA state
    // Invalid to not respond to any more PLDM Type 5 requests from the FD.
    deviceUpdaterState.set(DeviceUpdaterSequence::Invalid);

    if (completionCode && completionCode != PLDM_FWUP_ACTIVATION_NOT_REQUIRED)
    {
        if (completionCode == PLDM_ERROR_INVALID_DATA ||
            completionCode == PLDM_ERROR_INVALID_LENGTH)
        {
            diagnosticRequestBytes = diagnostics::packetBytes(requestBytes);
        }
        else
        {
            diagnosticRequestBytes.clear();
        }
        reportCommandFailure(PLDM_ACTIVATE_FIRMWARE,
                             diagnostics::FailureStage::completion,
                             completionCode, diagnosticRequestBytes);
        if (completionCode == PLDM_FWUP_SELF_CONTAINED_ACTIVATION_NOT_PERMITTED)
        {
            error(
                "Self-contained activation not permitted for endpoint ID '{EID}'",
                "EID", eid);
        }

#ifndef OEM_NVIDIA
        const auto& applicableComponents =
            std::get<ApplicableComponents>(fwDeviceIDRecord);
        for (size_t compIndex = 0; compIndex < applicableComponents.size();
             compIndex++)
        {
            if (isComponentFailed(compIndex))
            {
                continue;
            }
            updateManager->createMessageRegistry(
                eid, fwDeviceIDRecord, compIndex, activateFailed, "",
                PLDM_ACTIVATE_FIRMWARE, completionCode);
        }
#endif
        error("Failed to activate firmware response for endpoint ID '{EID}', "
              "completion code '{CC}'",
              "EID", eid, "CC", completionCode);
        updateManager->updateDeviceCompletion(eid, false);
        deviceUpdaterState.set(DeviceUpdaterSequence::Invalid);
        co_return PLDM_ERROR;
    }
    if (completionCode == PLDM_FWUP_ACTIVATION_NOT_REQUIRED)
    {
        // Firmware is already active, so the device does not need a reboot to
        // finish activation. A reboot is still required so SPDM measurements
        // are taken against the new firmware.
        info(
            "ActivateFirmware returned ACTIVATION_NOT_REQUIRED for endpoint ID '{EID}'. Firmware is already active; reboot is required for SPDM measurement",
            "EID", eid);
    }

    bool selfContainedActivation = isLiveActivationSupported();
    if (selfContainedActivation)
    {
        if (estimatedTimeForActivation > 0)
        {
            info("Self-contained activation in progress for EID={EID}, "
                 "estimated time: {TIME} seconds",
                 "EID", eid, "TIME", estimatedTimeForActivation);

            co_await waitForSelfContainedActivation(estimatedTimeForActivation);
        }
        else
        {
            info("Self-contained activation with zero estimated time for "
                 "EID={EID}, checking status immediately",
                 "EID", eid);

            bool failureReported = false;
            const bool deviceOnlyDiagnostics =
                getNvidiaUpdateMessageDefinition(
                    NvidiaUpdateMessage::pldmCommandEncodingFailed)
                    .has_value();
            auto status = co_await pollSelfContainedActivationStatus(
                failureReported, deviceOnlyDiagnostics);

            if (status == ActivationPollStatus::Success)
            {
                info("Self-contained activation successful for EID={EID}",
                     "EID", eid);

                const auto& applicableComponents =
                    std::get<ApplicableComponents>(fwDeviceIDRecord);
                for (size_t compIndex = 0;
                     compIndex < applicableComponents.size(); compIndex++)
                {
                    if (componentUpdaterMap[compIndex].second == true)
                    {
                        updateManager->createMessageRegistry(
                            eid, fwDeviceIDRecord, compIndex,
                            activateSuccessful);
                    }
                }

                co_await refreshInventoryAfterActivation();

                updateManager->updateDeviceCompletion(eid, true,
                                                      successCompNames);

                deviceUpdaterState.nextState(deviceUpdaterState.current,
                                             componentIndex, numComponents);
            }
            else
            {
                completeImmediateActivationFailure(failureReported);
            }
        }
    }
    else
    {
        const auto& applicableComponents =
            std::get<ApplicableComponents>(fwDeviceIDRecord);
        for (size_t compIndex = 0; compIndex < applicableComponents.size();
             compIndex++)
        {
            if (componentUpdaterMap[compIndex].second == true)
            {
                updateManager->createMessageRegistry(
                    eid, fwDeviceIDRecord, compIndex, awaitToActivate,
                    updateManager->getActivationMethod(
                        awaitToActivateMethods(compIndex)));
            }
        }

        updateManager->updateDeviceCompletion(eid, true, successCompNames);
        deviceUpdaterState.nextState(deviceUpdaterState.current, componentIndex,
                                     numComponents);
    }

    co_return PLDM_SUCCESS;
}

exec::task<int> DeviceUpdater::updateComponentCompletion(
    const size_t compIndex, const ComponentUpdateStatus compStatus)
{
    if (timeoutCancellationRequested)
    {
        co_return PLDM_SUCCESS;
    }

    if (compIndex != componentIndex ||
        !completedComponentIndices.insert(compIndex).second)
    {
        error(
            "Ignoring stale component update completion. EID={EID}, "
            "ComponentIndex={COMPONENTINDEX}, CurrentComponentIndex={CURRENTINDEX}",
            "EID", eid, "COMPONENTINDEX", compIndex, "CURRENTINDEX",
            componentIndex);
        co_return PLDM_SUCCESS;
    }

    if (compStatus == ComponentUpdateStatus::UpdateComplete)
    {
        componentUpdaterMap[compIndex].second = true;
    }
    else
    {
        componentUpdaterMap[compIndex].second = false;
    }
    const auto& applicableComponents =
        std::get<ApplicableComponents>(fwDeviceIDRecord);
    if (compStatus == ComponentUpdateStatus::UpdateComplete)
    {
        successCompNames.emplace_back(updateManager->getComponentName(
            eid, fwDeviceIDRecord, componentIndex));
    }
    if (compIndex + 1 < applicableComponents.size())
    {
        updateManager->markComponentUpdateCompleted(); // for previous component
        componentIndex++;
        std::unique_ptr<ComponentUpdater> compUpdater =
            std::make_unique<ComponentUpdater>(
                eid, package, packageSize, fwDeviceIDRecord, compImageInfos,
                compInfo, compIdNameInfo, maxTransferSize, updateManager, this,
                componentIndex);
        componentUpdaterMap.emplace(
            componentIndex, std::make_pair(std::move(compUpdater), false));
        auto rc = co_await componentUpdaterMap[componentIndex]
                      .first->startComponentUpdater();
        if (rc)
        {
            error("Error starting component updater for index {INDEX}", "INDEX",
                  componentIndex);
            co_return rc;
        }
        co_return PLDM_SUCCESS;
    }

    for (const auto& compUpdater : componentUpdaterMap)
    {
        if (compUpdater.second.second == true)
        {
            auto rc = co_await sendActivateFirmwareRequest();
            if (rc)
            {
                error("Error while sending ActivateFirmware.");
                co_return PLDM_ERROR;
            }
            co_return PLDM_SUCCESS;
        }
    }

    auto rc = co_await sendCancelUpdateRequest();
    if (rc)
    {
        error("Error while sending CancelUpdate.");
        updateManager->updateDeviceCompletion(eid, false);
        co_return PLDM_ERROR;
    }
    if (compStatus != ComponentUpdateStatus::UpdateFailed)
    {
        updateManager->updateDeviceCompletion(eid, true);
    }
    else
    {
        updateManager->updateDeviceCompletion(eid, false);
    }
    co_return PLDM_SUCCESS;
}

exec::task<int> DeviceUpdater::sendCancelUpdateRequest()
{
    deviceUpdaterState.set(DeviceUpdaterSequence::CancelUpdate);
    auto instanceIdResult = updateManager->instanceIdDb.next(eid);
    if (!instanceIdResult)
    {
        throw pldm::InstanceIdError(instanceIdResult.error());
    }
    auto instanceId = instanceIdResult.value();
    Request request(sizeof(pldm_msg_hdr));
    auto requestMsg = reinterpret_cast<pldm_msg*>(request.data());
    const pldm_msg* response = nullptr;
    size_t respMsgLen = 0;

    auto rc = encode_cancel_update_req(instanceId, requestMsg,
                                       PLDM_CANCEL_UPDATE_REQ_BYTES);
    if (rc)
    {
        updateManager->instanceIdDb.free(eid, instanceId);
        error("encode_cancel_update_req failed, EID={EID}, RC={RC}", "EID", eid,
              "RC", rc);
        deviceUpdaterState.set(DeviceUpdaterSequence::Invalid);
        updateManager->updateDeviceCompletion(eid, false);
        co_return rc;
    }

    printBuffer(pldm::utils::Tx, request,
                ("Send CancelUpdate for EID=" + std::to_string(eid)));
    rc = co_await sendRecvPldmMsgOverMctp(updateManager->handler, eid, request,
                                          &response, &respMsgLen);
    if (rc)
    {
        error("Error while sending mctp request for CancelUpdate. EID={EID}",
              "EID", eid);

        if (rc == PLDM_REQUESTER_MCTP_TRANSPORT_ERROR)
        {
            handleTransportError(updateManager->handler, eid, "CancelUpdate");
        }
        else
        {
            [[maybe_unused]] bool logged = queryDeviceStatusAndLog(eid);
        }
        co_return rc;
    }
    rc = co_await processCancelUpdateResponse(eid, response, respMsgLen);
    if (rc)
    {
        error("Error while processing CancelUpdate Response. EID={EID}", "EID",
              eid);
    }
    co_return rc;
}

exec::task<int> DeviceUpdater::processCancelUpdateResponse(
    mctp_eid_t eid, const pldm_msg* response, size_t respMsgLen)
{
    printBuffer(pldm::utils::Rx, response, respMsgLen,
                ("Received CancelUpdate Response from EID=" +
                 std::to_string(eid)));

    uint8_t completionCode = 0;
    bool8_t nonFunctioningComponentIndication{};
    bitfield64_t nonFunctioningComponentBitmap{0};
    auto rc = decode_cancel_update_resp(response, respMsgLen, &completionCode,
                                        &nonFunctioningComponentIndication,
                                        &nonFunctioningComponentBitmap);
    if (rc)
    {
        error("Decoding CancelUpdate response failed, EID={EID}, CC={CC}",
              "EID", eid, "CC", completionCode);
        deviceUpdaterState.set(DeviceUpdaterSequence::Invalid);
        co_return rc;
    }
    if (completionCode && completionCode != PLDM_FWUP_NOT_IN_UPDATE_MODE)
    {
        error("CancelUpdate response failed with error, EID={EID}, CC={CC}",
              "EID", eid, "CC", completionCode);
        deviceUpdaterState.set(DeviceUpdaterSequence::Invalid);
        co_return PLDM_ERROR;
    }
    co_return PLDM_SUCCESS;
}

bool DeviceUpdater::isComponentFailed(size_t compIndex) const
{
    return componentUpdaterMap.contains(compIndex) &&
           !componentUpdaterMap.at(compIndex).second;
}

bitfield16_t DeviceUpdater::awaitToActivateMethods(size_t compIndex) const
{
    auto methods = componentActivationModifications;
    // No 0x01 override (DSP0267 Table 37): report the advertised methods.
    if (methods.value == 0 && !isDownstreamUpdate())
    {
        const auto& applicableComponents =
            std::get<ApplicableComponents>(fwDeviceIDRecord);
        auto it = compInfo.find(
            getCompKey(compImageInfos[applicableComponents[compIndex]]));
        if (it != compInfo.end())
        {
            methods.value = std::get<CompActivationMethods>(it->second);
        }
    }
    // AwaitToActivate is only sent when self-contained activation is not used.
    methods.value &=
        static_cast<uint16_t>(~(1U << PLDM_ACTIVATION_SELF_CONTAINED));
    return methods;
}

bool DeviceUpdater::isLiveActivationSupported() const
{
    const auto& applicableComponents =
        std::get<ApplicableComponents>(fwDeviceIDRecord);

    if (isDownstreamUpdate())
    {
        // A downstream device's activation-method capability lives in
        // downstreamComponentInfoMap (populated from
        // GetDownstreamFirmwareParameters), not in compInfo -- compInfo is
        // always empty for a downstream update (see UpdateManager::
        // processStream). Look the device's real advertised methods up
        // there instead of unconditionally requesting self-contained
        // activation.
        const auto& job = getDownstreamJob();
        if (!downstreamComponentInfo ||
            !downstreamComponentInfo->contains(job.deviceIndex))
        {
            return false;
        }
        auto activationMethods =
            std::get<1>(downstreamComponentInfo->at(job.deviceIndex));
        if (!(activationMethods & (1 << PLDM_ACTIVATION_SELF_CONTAINED)))
        {
            return false;
        }
    }
    else if (compInfo.empty())
    {
        return false;
    }

    bool userRequestsImmediate = updateManager->isApplyTimeImmediate();
    bool packageRequestsSelfContained = false;

    for (const auto& compIndex : applicableComponents)
    {
        const auto& comp = compImageInfos[compIndex];

        if (!isDownstreamUpdate())
        {
            auto compInfoIter = compInfo.find(getCompKey(comp));
            if (compInfoIter == compInfo.end())
            {
                return false;
            }

            auto activationMethods = std::get<2>(compInfoIter->second);
            if (!(activationMethods & (1 << PLDM_ACTIVATION_SELF_CONTAINED)))
            {
                return false;
            }
        }

        auto reqCompActivationMethod = std::get<static_cast<size_t>(
            ComponentImageInfoPos::ReqCompActivationMethodPos)>(comp);
        if (reqCompActivationMethod.test(PLDM_ACTIVATION_SELF_CONTAINED))
        {
            packageRequestsSelfContained = true;
        }
    }

    // ComponentActivationMethodsModifications is only populated by the FD
    // when ApplyComplete reports PLDM_FWUP_APPLY_SUCCESS_WITH_ACTIVATION_METHOD
    // (DSP0267 Table 26), i.e. an explicit runtime change to the
    // originally-advertised ComponentActivationMethods. In the common case
    // (plain PLDM_FWUP_APPLY_SUCCESS) it stays zero/unset, and self-contained
    // support already established above from the device's advertised
    // ComponentActivationMethods must not be vetoed by an unpopulated
    // modifications field -- only an explicit modification that excludes
    // self-contained should override that earlier determination. Without
    // this check, a device that advertises only self-contained support (no
    // other activation method available at all) could never have its update
    // completed, since the alternative methods it doesn't support could
    // never be used either.
    //
    // The Immediate apply time asks for an in-service update (ISSU): the
    // self-contained request then still goes out, so that the device
    // itself answers why it cannot activate that way and can record it.
    // accumulateActivationModifications() reports the component in the task.
    if (applyCompleteExcludesSelfContained() && !userRequestsImmediate)
    {
        return false;
    }

    if (!userRequestsImmediate && !packageRequestsSelfContained)
    {
        return false;
    }

    return true;
}

void DeviceUpdater::accumulateActivationModifications(
    size_t componentIndex, bitfield16_t compActivationModification)
{
    componentActivationModifications.value |= compActivationModification.value;

    const bool droppedSelfContained = compActivationModification.value != 0 &&
                                      !(compActivationModification.value &
                                        (1 << PLDM_ACTIVATION_SELF_CONTAINED));
    // Under Immediate the self-contained request still goes out; see
    // isLiveActivationSupported()
    if (!droppedSelfContained || !updateManager->isApplyTimeImmediate() ||
        !isLiveActivationSupported())
    {
        return;
    }
    // A component without an inventory name is named by its device
    auto component =
        updateManager->getComponentName(eid, fwDeviceIDRecord, componentIndex);
    if (component.empty())
    {
        component = updateManager->getDeviceName(eid);
    }
    error(
        "ISSU: {COMPONENT} (EID={EID}) dropped self-contained activation in ApplyComplete; the self-contained ActivateFirmware is sent anyway",
        "COMPONENT", component, "EID", eid);
    logFirmwareUpdateMessage(NvidiaUpdateMessage::issuActivationMethodChanged,
                             {.component = component});
}

bool DeviceUpdater::applyCompleteExcludesSelfContained() const
{
    return componentActivationModifications.value != 0 &&
           !(componentActivationModifications.value &
             (1 << PLDM_ACTIVATION_SELF_CONTAINED));
}

exec::task<void> DeviceUpdater::waitForSelfContainedActivation(
    uint16_t estimatedTime)
{
    uint16_t numPolls = (estimatedTime / activationPollInterval.count()) + 1;
    uint64_t pollIntervalUsec =
        std::chrono::duration_cast<std::chrono::microseconds>(
            activationPollInterval)
            .count();

    info("Starting polling for self-contained activation, EID={EID}, "
         "estimated time: {TIME} seconds, poll interval: {INTERVAL} seconds, "
         "num polls: {NUMPOLLS}",
         "EID", eid, "TIME", estimatedTime, "INTERVAL",
         activationPollInterval.count(), "NUMPOLLS", numPolls);

    for (uint16_t pollCount = 0; pollCount < numPolls; pollCount++)
    {
        auto rc = co_await timer::Sleep(updateManager->event, pollIntervalUsec,
                                        timer::TimerEventPriority::NonPriority);
        if (rc != PLDM_SUCCESS)
        {
            error("Poll timer failed for self-contained activation for "
                  "endpoint ID {EID}",
                  "EID", eid);

            const auto& applicableComponents =
                std::get<ApplicableComponents>(fwDeviceIDRecord);
            for (size_t compIndex = 0; compIndex < applicableComponents.size();
                 compIndex++)
            {
                updateManager->createMessageRegistry(eid, fwDeviceIDRecord,
                                                     compIndex, activateFailed);
            }

            updateManager->updateDeviceCompletion(eid, false);
            deviceUpdaterState.set(DeviceUpdaterSequence::Invalid);
            co_return;
        }

        bool failureReported = false;
        auto status =
            co_await pollSelfContainedActivationStatus(failureReported);

        if (status == ActivationPollStatus::Success)
        {
            info("Self-contained activation successful for EID={EID} after "
                 "{POLLS} polls",
                 "EID", eid, "POLLS", pollCount + 1);

            const auto& applicableComponents =
                std::get<ApplicableComponents>(fwDeviceIDRecord);
            for (size_t compIndex = 0; compIndex < applicableComponents.size();
                 compIndex++)
            {
                if (componentUpdaterMap[compIndex].second == true)
                {
                    updateManager->createMessageRegistry(
                        eid, fwDeviceIDRecord, compIndex, activateSuccessful);
                }
            }

            co_await refreshInventoryAfterActivation();

            updateManager->updateDeviceCompletion(eid, true, successCompNames);
            deviceUpdaterState.nextState(deviceUpdaterState.current,
                                         componentIndex, numComponents);
            co_return;
        }
        if (status == ActivationPollStatus::Failed)
        {
            error("Self-contained activation failed during polling for "
                  "EID={EID}",
                  "EID", eid);

            if (!failureReported)
            {
                const auto& applicableComponents =
                    std::get<ApplicableComponents>(fwDeviceIDRecord);
                for (size_t compIndex = 0;
                     compIndex < applicableComponents.size(); compIndex++)
                {
                    if (isComponentFailed(compIndex))
                    {
                        continue;
                    }
                    updateManager->createMessageRegistry(
                        eid, fwDeviceIDRecord, compIndex, activateFailed);
                }
            }

            updateManager->updateDeviceCompletion(eid, false);
            deviceUpdaterState.set(DeviceUpdaterSequence::Invalid);
            co_return;
        }
    }

    reportActivationFailure(
        NvidiaUpdateMessage::selfContainedActivationTimedOut,
        std::to_string(estimatedTime));
    error("Self-contained activation timed out for EID={EID}", "EID", eid);

#ifndef OEM_NVIDIA
    const auto& applicableComponents =
        std::get<ApplicableComponents>(fwDeviceIDRecord);
    for (size_t compIndex = 0; compIndex < applicableComponents.size();
         compIndex++)
    {
        if (isComponentFailed(compIndex))
        {
            continue;
        }
        updateManager->createMessageRegistry(eid, fwDeviceIDRecord, compIndex,
                                             activateFailed);
    }
#endif

    updateManager->updateDeviceCompletion(eid, false);
    deviceUpdaterState.set(DeviceUpdaterSequence::Invalid);
}

void DeviceUpdater::completeImmediateActivationFailure(
    [[maybe_unused]] bool failureReported)
{
    error("Self-contained activation failed for EID={EID}", "EID", eid);

#ifndef OEM_NVIDIA
    if (!failureReported)
    {
        const auto& applicableComponents =
            std::get<ApplicableComponents>(fwDeviceIDRecord);
        for (size_t compIndex = 0; compIndex < applicableComponents.size();
             compIndex++)
        {
            updateManager->createMessageRegistry(eid, fwDeviceIDRecord,
                                                 compIndex, activateFailed);
        }
    }
#endif

    updateManager->updateDeviceCompletion(eid, false);
    deviceUpdaterState.set(DeviceUpdaterSequence::Invalid);
}

bool DeviceUpdater::reportImmediateActivationPollFailure(
    bool statusLogged, diagnostics::FailureStage stage, int rc,
    std::string_view bytes)
{
    if (statusLogged)
    {
        return true;
    }
    if (stage == diagnostics::FailureStage::timeout &&
        rc != PLDM_ERROR_NOT_READY)
    {
        // A requester/transport return is not a device completion code.
        return reportActivationFailure(
            NvidiaUpdateMessage::selfContainedActivationStatusCheckFailed,
            std::format("GetStatus request failed (rc={})", rc));
    }
    const auto& components = std::get<ApplicableComponents>(fwDeviceIDRecord);
    for (size_t index = 0; index < components.size(); ++index)
    {
        if (isComponentFailed(index))
        {
            continue;
        }
        const auto diagnostic = diagnostics::commandFailure(
            PLDM_GET_STATUS, stage, updateManager->getDeviceName(eid), rc,
            bytes);
        logCommandDiagnostic(diagnostic);
        return diagnostic.message &&
               getNvidiaUpdateMessageDefinition(*diagnostic.message)
                   .has_value();
    }
    return false;
}

exec::task<ActivationPollStatus>
    DeviceUpdater::pollSelfContainedActivationStatus(bool& failureReported,
                                                     bool deviceOnlyDiagnostics)
{
    failureReported = false;
    auto instanceIdResult = updateManager->instanceIdDb.next(eid);
    if (!instanceIdResult)
    {
        throw pldm::InstanceIdError(instanceIdResult.error());
    }
    auto instanceId = instanceIdResult.value();
    Request request(sizeof(pldm_msg_hdr) + PLDM_GET_STATUS_REQ_BYTES);
    auto requestMsg = reinterpret_cast<pldm_msg*>(request.data());

    auto rc = encode_get_status_req(instanceId, requestMsg,
                                    PLDM_GET_STATUS_REQ_BYTES);
    if (rc)
    {
        if (deviceOnlyDiagnostics)
        {
            failureReported = reportImmediateActivationPollFailure(
                false, diagnostics::FailureStage::encoding, rc);
        }
        updateManager->instanceIdDb.free(eid, instanceId);
        error("Failed to encode get status req for endpoint ID '{EID}', "
              "response code '{RC}'",
              "EID", eid, "RC", rc);
        co_return ActivationPollStatus::Failed;
    }

    if (updateManager->fwDebug)
    {
        printBuffer(pldm::utils::Tx, request,
                    ("Send GetStatus (poll) for EID=" + std::to_string(eid)));
    }

    const pldm_msg* response = nullptr;
    size_t respMsgLen = 0;

    printBuffer(pldm::utils::Tx, request,
                ("Send GetStatus for EID=" + std::to_string(eid)));
    rc = co_await sendRecvPldmMsgOverMctp(updateManager->handler, eid, request,
                                          &response, &respMsgLen);

    if (rc)
    {
        error("Error while sending GetStatus request during Self activation"
              " EID={EID}, ComponentIndex={COMPONENTINDEX}",
              "EID", eid, "COMPONENTINDEX", componentIndex);

        bool logged = queryDeviceStatusAndLog(eid);
        if (deviceOnlyDiagnostics)
        {
            failureReported = reportImmediateActivationPollFailure(
                logged, diagnostics::FailureStage::timeout, rc);
        }
        else if (!logged)
        {
            auto [messageStatus, oemMessageId, oemMessageError, oemResolution] =
                getOemMessage(PLDM_GET_STATUS, COMMAND_TIMEOUT);
            if (messageStatus)
            {
                updateManager->createMessageRegistryResourceErrors(
                    eid, fwDeviceIDRecord, componentIndex, oemMessageId,
                    oemMessageError, oemResolution);
            }
        }
        co_return ActivationPollStatus::Failed;
    }

    printBuffer(pldm::utils::Rx, response, respMsgLen,
                ("Received GetStatus Response from EID=" +
                 std::to_string(eid)));

    co_return processSelfContainedActivationStatusResponse(
        response, respMsgLen, failureReported, deviceOnlyDiagnostics);
}

ActivationPollStatus
    DeviceUpdater::processSelfContainedActivationStatusResponse(
        const pldm_msg* response, size_t respMsgLen, bool& failureReported,
        bool deviceOnlyDiagnostics)
{
    uint8_t completionCode = 0;
    uint8_t currentState = 0;
    uint8_t previousState = 0;
    uint8_t auxState = 0;
    uint8_t auxStateStatus = 0;
    uint8_t progressPercent = 0;
    uint8_t reasonCode = 0;
    bitfield32_t updateOptionFlagsEnabled{};

    const auto rc = decode_get_status_resp(
        response, respMsgLen, &completionCode, &currentState, &previousState,
        &auxState, &auxStateStatus, &progressPercent, &reasonCode,
        &updateOptionFlagsEnabled);
    if (rc)
    {
        if (deviceOnlyDiagnostics)
        {
            failureReported = reportImmediateActivationPollFailure(
                false, diagnostics::FailureStage::decoding, rc,
                diagnostics::packetBytes(response, respMsgLen));
        }
        error("Failed to decode get status poll response for endpoint ID "
              "'{EID}', response code '{RC}'",
              "EID", eid, "RC", rc);
        return ActivationPollStatus::Failed;
    }

    if (completionCode)
    {
        failureReported = reportActivationFailure(
            NvidiaUpdateMessage::selfContainedActivationStatusCheckFailed,
            diagnostics::codeName(PLDM_GET_STATUS,
                                  diagnostics::FailureStage::completion,
                                  completionCode));
        error("GetStatus poll response failed with completion code '{CC}', "
              "EID={EID}",
              "CC", completionCode, "EID", eid);
        return ActivationPollStatus::Failed;
    }

    if (currentState == PLDM_FD_STATE_IDLE &&
        auxState == PLDM_FD_IDLE_LEARN_COMPONENTS_READ_XFER)
    {
        info("Activation poll: success detected for EID={EID}", "EID", eid);
        return ActivationPollStatus::Success;
    }
    if (currentState == PLDM_FD_STATE_ACTIVATE &&
        auxState == PLDM_FD_OPERATION_IN_PROGRESS)
    {
        info("Activation poll: still in progress for EID={EID}", "EID", eid);
        if (deviceOnlyDiagnostics)
        {
            // The zero-estimate path already treats InProgress as a failure.
            failureReported = reportActivationFailure(
                NvidiaUpdateMessage::selfContainedActivationFailed,
                "GetStatus still reports activation in progress after zero estimated activation time");
        }
        return ActivationPollStatus::InProgress;
    }

    failureReported = reportActivationFailure(
        NvidiaUpdateMessage::selfContainedActivationFailed,
        std::format(
            "CurrentState=0x{:02X}; AuxState=0x{:02X}; AuxStateStatus=0x{:02X}",
            currentState, auxState, auxStateStatus));
    error("Activation poll returned unexpected state for endpoint ID "
          "{EID}, FD state={STATE}, auxState={AUXSTATE}, "
          "auxStateStatus={AUXSTATUS}",
          "EID", eid, "STATE", currentState, "AUXSTATE", auxState, "AUXSTATUS",
          auxStateStatus);
    return ActivationPollStatus::Failed;
}

exec::task<void> DeviceUpdater::refreshInventoryAfterActivation()
{
    // refreshSingleEndpointCallback (InventoryManager::refreshSingleEndpoint)
    // refreshes this eid's own FD descriptors/parameters and then, mirroring
    // startFirmwareDiscoveryFlow(), attempts the downstream probe too. That
    // covers both a direct FD activation and a downstream device activation
    // (isDownstreamUpdate()) with a single call: for the latter, this eid is
    // the FDP whose downstream software inventory needs the refresh.
    if (!updateManager || !updateManager->refreshSingleEndpointCallback)
    {
        co_return;
    }

    info("Refreshing firmware inventory for EID={EID} after activation", "EID",
         eid);
    co_await updateManager->refreshSingleEndpointCallback(eid, true, false);
}

void DeviceUpdater::handleUpdateTimeout()
{
    if (timeoutCancellationRequested)
    {
        return;
    }

    timeoutCancellationRequested = true;

    for (auto& [_, compUpdater] : componentUpdaterMap)
    {
        if (compUpdater.first)
        {
            compUpdater.first->stopComponentUpdateTimers();
        }
    }

    exec::start_detached(
        stdexec::on(stdexec::inline_scheduler{}, cancelUpdateAfterTimeout()));
}

exec::task<int> DeviceUpdater::cancelUpdateAfterTimeout()
{
    static const std::string errorMessage =
        "Firmware update timed out and was cancelled";
    static const std::string resolution =
        "Perform force recovery and retry firmware update operation.";
    const auto& applicableComponents =
        std::get<ApplicableComponents>(fwDeviceIDRecord);

    for (size_t compIndex = 0; compIndex < applicableComponents.size();
         compIndex++)
    {
        auto it = componentUpdaterMap.find(compIndex);
        if (it != componentUpdaterMap.end() && it->second.second)
        {
            continue;
        }

        std::string compName =
            updateManager->getComponentName(eid, fwDeviceIDRecord, compIndex);

        createLogEntry(resourceErrorDetected, compName, errorMessage,
                       resolution);
    }

    auto rc = co_await sendCancelUpdateRequest();
    if (rc)
    {
        error("CancelUpdate failed for EID={EID}, RC={RC}", "EID", eid, "RC",
              rc);
    }

    deviceUpdaterState.set(DeviceUpdaterSequence::Invalid);
    updateManager->updateDeviceCompletion(eid, false);

    co_return rc;
}

} // namespace fw_update

} // namespace pldm
