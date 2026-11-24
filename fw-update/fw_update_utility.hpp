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

#include "libpldm/firmware_update.h"
#include "libpldm/pldm.h"

#include "common/types.hpp"

#include <phosphor-logging/lg2.hpp>
#include <sdbusplus/async.hpp>

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace pldm
{

namespace utils
{
void printBuffer(bool isTx, const std::vector<uint8_t>& buffer);
} // namespace utils

namespace requester
{
class Request;

template <class RequestInterface>
class Handler;
} // namespace requester

namespace fw_update
{

PHOSPHOR_LOG2_USING;

using RequesterHandler = requester::Handler<pldm::requester::Request>;
using ComponentIndex = size_t;

/**
 * @brief Print debug logs for firmware update.
 * This variant of printBuffer takes integer vector as an input
 *
 * @param[in] isTx - True if the buffer is an outgoing PLDM message, false
 * if the buffer is an incoming PLDM message
 * @param[in] buffer - integer vector buffer to log
 * @param[in] message - Message string for logging
 */
inline void printBuffer(bool isTx, const std::vector<uint8_t>& buffer,
                        const std::string& message)
{
    info("{INFO_MESSAGE}", "INFO_MESSAGE", message);
    pldm::utils::printBuffer(isTx, buffer);
}

/**
 * @brief Print debug logs for firmware update.
 * This variant of printBuffer takes pldm_msg* buffer as an input.
 *
 * @param[in] isTx - True if the buffer is an outgoing PLDM message, false
 * if the buffer is an incoming PLDM message
 * @param[in] buffer - pldm message buffer to log
 * @param[in] bufferLen - pldm message buffer length
 * @param[in] message - Message string for logging
 */
inline void printBuffer(bool isTx, const pldm_msg* buffer, size_t bufferLen,
                        const std::string& message)
{
    info("{INFO_MESSAGE}", "INFO_MESSAGE", message);
    auto ptr = reinterpret_cast<const uint8_t*>(buffer);
    auto outBuffer =
        std::vector<uint8_t>(ptr, ptr + (sizeof(pldm_msg_hdr) + bufferLen));
    pldm::utils::printBuffer(isTx, outBuffer);
}

/** @brief Send COMMAND_NOT_EXPECTED response sent by DeviceUpdater when it
 * receives a command from the FD out of sequence from when it is expected.
 *
 *  @param[in] request - PLDM request message
 *  @param[in] requestLen - PLDM request message length
 */
inline Response sendCommandNotExpectedResponse(const pldm_msg* request,
                                               size_t /*requestLen*/)
{
    Response response(sizeof(pldm_msg), 0);
    auto ptr = reinterpret_cast<pldm_msg*>(response.data());
    auto rc = encode_cc_only_resp(request->hdr.instance_id, request->hdr.type,
                                  request->hdr.command,
                                  PLDM_FWUP_COMMAND_NOT_EXPECTED, ptr);
    assert(rc == PLDM_SUCCESS);
    return response;
}

exec::task<int> sendRecvPldmMsgOverMctp(
    RequesterHandler& handle, mctp_eid_t eid, Request& request,
    const pldm_msg** responseMsg, size_t* responseLen);

/** @brief Handle PLDM transport error for firmware update requests
 *
 *  This function logs MCTP transport errors with full context (command name,
 *  EID, payload, error details). It queries the handler for Type 5 transport
 *  errors and logs them appropriately.
 *
 *  Transport errors are infrastructure/connectivity issues:
 *  - EHOSTUNREACH, ETIMEDOUT, EPROTO, reassembly failures
 *  - Both TX and RX direction errors
 *  - Emits a Redfish event through createMctpTransportRedfishEvent()
 *  - Examples: Device unreachable, link down, packet reassembly failure
 *
 *  This function should ONLY be called when rc ==
 * PLDM_REQUESTER_MCTP_TRANSPORT_ERROR. Timeout and other application errors
 * should be handled separately by caller.
 *
 *  @return True if a transport Redfish event was emitted.
 *
 *  @param[in] handler - Requester handler with transport error tracking
 *  @param[in] eid - Endpoint ID that failed
 *  @param[in] commandName - Name of PLDM command for logging (e.g.,
 * "RequestUpdate")
 *  @param[in] pldmType - PLDM type to filter errors (default: PLDM_FWUP for
 * Type 5, can also use PLDM_BASE for Type 0)
 *  @param[in] critical - Emit the transport Redfish event at Critical
 * severity for explicitly targeted endpoints or PreUpdateValidation failures.
 */
bool handleTransportError(RequesterHandler& handler, mctp_eid_t eid,
                          const std::string& commandName,
                          uint8_t pldmType = PLDM_FWUP, bool critical = false);

} // namespace fw_update

} // namespace pldm
