// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright OpenBMC Authors
#pragma once

#include "error_handling.hpp"

#include <algorithm>
#include <cstdint>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace pldm::fw_update::diagnostics
{
enum class FailureStage
{
    encoding,
    decoding,
    completion,
    timeout
};

/** @brief Owned command diagnostic.
 *
 *  Discovery may store, copy, or move this object before logging.
 *  messageFacts() views these strings and is valid only while this object
 *  is alive.
 */
struct CommandDiagnostic
{
    /** @brief Selected registry message. Empty when there is nothing to log. */
    std::optional<NvidiaUpdateMessage> message;

    /** @brief Command name supplied to the registry, such as RequestUpdate. */
    std::string command;

    /** @brief Device name supplied to the registry. */
    std::string device;

    /** @brief Component name supplied to a component-response message. */
    std::string component;

    /** @brief Package version supplied to a component-response message. */
    std::string packageVersion;

    /** @brief Formatted completion-code text used as the code argument.
     *
     *  This is not the registry resolution.
     */
    std::string reason;

    /** @brief Bounded packet text supplied as a registry argument. */
    std::string packetSnapshot;

    /** @brief Registry argument views. Valid only while this object is alive.
     */
    NvidiaUpdateMessageFacts messageFacts() const
    {
        return {.packageVersion = packageVersion,
                .device = device,
                .component = component,
                .command = command,
                .reason = reason,
                .packetSnapshot = packetSnapshot};
    }
};

inline std::string codeName(pldm_firmware_update_commands command,
                            FailureStage failure, int code)
{
    // Local library errors are signed return values, not wire completion codes.
    if (code < 0)
    {
        return std::to_string(code);
    }
    std::string_view name;
    switch (code)
    {
        case PLDM_SUCCESS:
            name = "PLDM_SUCCESS";
            break;
        case PLDM_ERROR:
            name = "PLDM_ERROR";
            break;
        case PLDM_ERROR_INVALID_DATA:
            name = "PLDM_ERROR_INVALID_DATA";
            break;
        case PLDM_ERROR_INVALID_LENGTH:
            name = "PLDM_ERROR_INVALID_LENGTH";
            break;
        case PLDM_ERROR_NOT_READY:
            name = "PLDM_ERROR_NOT_READY";
            break;
        default:
            break;
    }
    // Firmware-update completion codes are command-specific. Do not attach
    // firmware-device result names to a decoder's local return value.
    if (name.empty() && failure == FailureStage::completion)
    {
        if (code == PLDM_FWUP_INVALID_STATE_FOR_COMMAND)
        {
            name = "PLDM_FWUP_INVALID_STATE_FOR_COMMAND";
        }
        else if (code == PLDM_FWUP_NOT_IN_UPDATE_MODE)
        {
            name = "PLDM_FWUP_NOT_IN_UPDATE_MODE";
        }
        else if (command == PLDM_REQUEST_UPDATE &&
                 code == PLDM_FWUP_ALREADY_IN_UPDATE_MODE)
        {
            name = "PLDM_FWUP_ALREADY_IN_UPDATE_MODE";
        }
        else if (command == PLDM_REQUEST_UPDATE &&
                 code == PLDM_FWUP_UNABLE_TO_INITIATE_UPDATE)
        {
            name = "PLDM_FWUP_UNABLE_TO_INITIATE_UPDATE";
        }
        else if (command == PLDM_REQUEST_UPDATE &&
                 code == PLDM_FWUP_RETRY_REQUEST_UPDATE)
        {
            name = "PLDM_FWUP_RETRY_REQUEST_UPDATE";
        }
        else if (command == PLDM_PASS_COMPONENT_TABLE &&
                 code == PLDM_FWUP_PACKAGE_DATA_ERROR)
        {
            name = "PLDM_FWUP_PACKAGE_DATA_ERROR";
        }
        else if (command == PLDM_UPDATE_COMPONENT &&
                 code == PLDM_FWUP_BUSY_IN_BACKGROUND)
        {
            name = "PLDM_FWUP_BUSY_IN_BACKGROUND";
        }
    }
    return name.empty() ? std::format("0x{:02X}", code)
                        : std::format("{} (0x{:02X})", name, code);
}

inline std::string packetBytes(std::span<const uint8_t> bytes)
{
    constexpr size_t maxBytes = 64;
    std::string result;
    for (auto byte : bytes.first(std::min(bytes.size(), maxBytes)))
    {
        if (!result.empty())
        {
            result += ' ';
        }
        result += std::format("{:02X}", byte);
    }
    if (bytes.size() > maxBytes)
    {
        result += std::format(" ... ({} bytes total)", bytes.size());
    }
    return result.empty() ? "unavailable" : result;
}

inline std::string packetBytes(const pldm_msg* message, size_t payloadLength)
{
    if (message == nullptr)
    {
        return "unavailable";
    }
    return packetBytes({reinterpret_cast<const uint8_t*>(message),
                        sizeof(pldm_msg_hdr) + payloadLength});
}

inline CommandDiagnostic commandFailure(
    pldm_firmware_update_commands command, FailureStage failure,
    const std::string& device, int code, std::string_view bytes = {})
{
    using M = NvidiaUpdateMessage;
    CommandDiagnostic result;
    result.message = M::pldmCommandFailed;
    result.command = firmwareUpdateCommandName(command);
    result.device = device;
    result.reason = codeName(command, failure, code);
    result.packetSnapshot = bytes.empty() ? "unavailable" : std::string(bytes);
    switch (failure)
    {
        case FailureStage::encoding:
            result.message = M::pldmCommandEncodingFailed;
            return result;
        case FailureStage::decoding:
            result.message = M::pldmCommandDecodingFailed;
            return result;
        case FailureStage::timeout:
            result.message = M::pldmCommandResponseTimedOut;
            return result;
        case FailureStage::completion:
            break;
    }
    if (code == PLDM_ERROR_INVALID_DATA || code == PLDM_ERROR_INVALID_LENGTH)
    {
        result.message = M::pldmCommandInputInvalid;
    }
    else if (code == PLDM_ERROR_NOT_READY &&
             (command == PLDM_QUERY_DEVICE_IDENTIFIERS ||
              command == PLDM_GET_FIRMWARE_PARAMETERS ||
              command == PLDM_REQUEST_UPDATE))
    {
        result.message = M::pldmDeviceNotReady;
    }
    else if (command == PLDM_REQUEST_UPDATE)
    {
        if (code == PLDM_FWUP_ALREADY_IN_UPDATE_MODE)
        {
            result.message = M::firmwareDeviceAlreadyInUpdateMode;
        }
        else if (code == PLDM_FWUP_UNABLE_TO_INITIATE_UPDATE)
        {
            result.message = M::firmwareDeviceUnableToEnterUpdateMode;
        }
        else if (code == PLDM_FWUP_RETRY_REQUEST_UPDATE)
        {
            result.message = M::firmwareUpdateRetryRequested;
        }
    }
    else if (command == PLDM_ACTIVATE_FIRMWARE)
    {
        if (code == PLDM_FWUP_INCOMPLETE_UPDATE)
        {
            result.message = M::firmwareDeviceUpdateIncomplete;
        }
        else if (code == PLDM_FWUP_SELF_CONTAINED_ACTIVATION_NOT_PERMITTED)
        {
            result.message = M::selfContainedActivationNotPermitted;
        }
    }
    return result;
}

inline CommandDiagnostic componentResponse(
    pldm_firmware_update_commands command, const std::string& device,
    const std::string& component, const std::string& packageVersion,
    uint8_t code)
{
    using M = NvidiaUpdateMessage;
    const bool advisory = command == PLDM_PASS_COMPONENT_TABLE;
    CommandDiagnostic result;
    result.message = advisory ? M::pldmComponentResponseFailed
                              : M::componentUpdateRejected;
    result.device = device;
    result.component = component;
    result.packageVersion = packageVersion;
    result.reason = std::format("0x{:02X}", code);
    if (advisory && (code == PLDM_CRC_COMP_COMPARISON_STAMP_IDENTICAL ||
                     code == PLDM_CRC_COMP_VER_STR_IDENTICAL))
    {
        // The device already runs this image, as on every same-version
        // update. UpdateComponent reports the component if the device
        // declines it.
        result.message.reset();
    }
    else if (advisory && code == PLDM_CRC_COMP_NOT_SUPPORTED)
    {
        result.message = M::componentImageNotSupported;
    }
    else if (advisory && code == PLDM_CRC_INCOMPLETE_COMP_IMAGE_SET)
    {
        result.message = M::componentImageSetIncomplete;
    }
    else if (!advisory && code == PLDM_CCRC_INCOMPLETE_COMP_IMAGE_SET)
    {
        result.message = M::componentUpdateImageSetIncomplete;
        result.reason = "INCOMPLETE_COMPONENT_IMAGE_SET (0x08)";
    }
    else if (!advisory && code == fwUpdateBlocked)
    {
        result.message = M::componentUpdateBlocked;
        result.reason = "fwUpdateBlocked (0xD0)";
    }
    return result;
}
} // namespace pldm::fw_update::diagnostics

namespace pldm::fw_update
{
/** @brief Emit using the shared definition; an override affects only this log.
 */
inline void logCommandDiagnostic(
    const diagnostics::CommandDiagnostic& diagnostic,
    std::optional<LogLevel> overrideLevel = std::nullopt)
{
    if (diagnostic.message)
    {
        logFirmwareUpdateMessage(*diagnostic.message, diagnostic.messageFacts(),
                                 overrideLevel);
    }
}
} // namespace pldm::fw_update
