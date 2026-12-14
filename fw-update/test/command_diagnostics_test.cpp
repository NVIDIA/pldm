// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright OpenBMC Authors
#include "fw-update/command_diagnostics.hpp"

#include <array>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace pldm::fw_update::diagnostics
{
namespace
{
using M = NvidiaUpdateMessage;
using S = NvidiaUpdateMessageSeverity;
constexpr std::array commands{
    PLDM_QUERY_DEVICE_IDENTIFIERS, PLDM_GET_FIRMWARE_PARAMETERS,
    PLDM_REQUEST_UPDATE,           PLDM_PASS_COMPONENT_TABLE,
    PLDM_UPDATE_COMPONENT,         PLDM_TRANSFER_COMPLETE,
    PLDM_VERIFY_COMPLETE,          PLDM_APPLY_COMPLETE,
    PLDM_ACTIVATE_FIRMWARE,        PLDM_GET_STATUS};

#ifdef OEM_NVIDIA
void expectDiagnostic(const CommandDiagnostic& diagnostic, M message,
                      std::string_view id, const std::vector<std::string>& args,
                      S severity = S::critical)
{
    ASSERT_EQ(diagnostic.message, message);
    const auto definition =
        getNvidiaUpdateMessageDefinition(*diagnostic.message);
    ASSERT_TRUE(definition);
    EXPECT_EQ(definition->messageId, id);
    EXPECT_EQ(definition->severity, severity);
    EXPECT_FALSE(definition->resolution.empty());
    EXPECT_EQ(
        nvidiaUpdateMessageArguments(*definition, diagnostic.messageFacts()),
        args);
}

TEST(CommandDiagnostics, EncoderDecoderCompletionAndTimeoutDefinitions)
{
    for (const auto command : commands)
    {
        const auto name = std::string(firmwareUpdateCommandName(command));
        SCOPED_TRACE(name);
        expectDiagnostic(commandFailure(command, FailureStage::encoding,
                                        "DeviceA", PLDM_ERROR_INVALID_DATA),
                         M::pldmCommandEncodingFailed,
                         "NvidiaUpdate.1.4.PLDMCommandEncodingFailed",
                         {name, "DeviceA", "PLDM_ERROR_INVALID_DATA (0x02)"});
        expectDiagnostic(
            commandFailure(command, FailureStage::decoding, "DeviceA",
                           PLDM_ERROR_INVALID_LENGTH, "00 05 14"),
            M::pldmCommandDecodingFailed,
            "NvidiaUpdate.1.4.PLDMCommandDecodingFailed",
            {name, "DeviceA", "PLDM_ERROR_INVALID_LENGTH (0x03)", "00 05 14"});
        expectDiagnostic(
            commandFailure(command, FailureStage::completion, "DeviceA",
                           PLDM_ERROR_INVALID_DATA, "80 05 10"),
            M::pldmCommandInputInvalid,
            "NvidiaUpdate.1.4.PLDMCommandInputInvalid",
            {name, "DeviceA", "PLDM_ERROR_INVALID_DATA (0x02)", "80 05 10"});
        expectDiagnostic(
            commandFailure(command, FailureStage::completion, "DeviceA", 0xFF),
            M::pldmCommandFailed, "NvidiaUpdate.1.4.PLDMCommandFailed",
            {name, "DeviceA", "0xFF"});
        expectDiagnostic(commandFailure(command, FailureStage::timeout,
                                        "DeviceA", PLDM_ERROR_NOT_READY),
                         M::pldmCommandResponseTimedOut,
                         "NvidiaUpdate.1.4.PLDMCommandResponseTimedOut",
                         {name, "DeviceA"});
    }
}

TEST(CommandDiagnostics, LocalErrorsCannotAcquireCompletionCodeNames)
{
    for (const auto stage : {FailureStage::encoding, FailureStage::decoding})
    {
        for (const int code : {-1, -22, -2147483647})
        {
            const auto diagnostic =
                commandFailure(PLDM_REQUEST_UPDATE, stage, "D", code);
            expectDiagnostic(
                diagnostic,
                stage == FailureStage::encoding ? M::pldmCommandEncodingFailed
                                                : M::pldmCommandDecodingFailed,
                stage == FailureStage::encoding
                    ? "NvidiaUpdate.1.4.PLDMCommandEncodingFailed"
                    : "NvidiaUpdate.1.4.PLDMCommandDecodingFailed",
                stage == FailureStage::encoding
                    ? std::vector<std::string>{"RequestUpdate", "D",
                                               std::to_string(code)}
                    : std::vector<std::string>{"RequestUpdate", "D",
                                               std::to_string(code),
                                               "unavailable"});
        }
        EXPECT_EQ(codeName(PLDM_REQUEST_UPDATE, stage,
                           PLDM_FWUP_ALREADY_IN_UPDATE_MODE),
                  "0x81");
        EXPECT_EQ(codeName(PLDM_GET_STATUS, stage,
                           PLDM_FWUP_INVALID_STATE_FOR_COMMAND),
                  "0x84");
    }
    EXPECT_EQ(codeName(PLDM_GET_STATUS, FailureStage::completion,
                       PLDM_FWUP_INVALID_STATE_FOR_COMMAND),
              "PLDM_FWUP_INVALID_STATE_FOR_COMMAND (0x84)");
    EXPECT_EQ(codeName(PLDM_GET_STATUS, FailureStage::completion,
                       PLDM_FWUP_ALREADY_IN_UPDATE_MODE),
              "0x81");
}

TEST(CommandDiagnostics, SpecializedCommandDefinitionsPreserveArgumentOrder)
{
    struct Case
    {
        pldm_firmware_update_commands command;
        int code;
        M message;
        const char* id;
        std::vector<std::string> args;
    };
    const std::vector<Case> cases{
        {PLDM_QUERY_DEVICE_IDENTIFIERS,
         PLDM_ERROR_NOT_READY,
         M::pldmDeviceNotReady,
         "NvidiaUpdate.1.4.PLDMDeviceNotReady",
         {"D", "QueryDeviceIdentifiers"}},
        {PLDM_REQUEST_UPDATE,
         PLDM_FWUP_ALREADY_IN_UPDATE_MODE,
         M::firmwareDeviceAlreadyInUpdateMode,
         "NvidiaUpdate.1.4.FirmwareDeviceAlreadyInUpdateMode",
         {"D", "RequestUpdate"}},
        {PLDM_REQUEST_UPDATE,
         PLDM_FWUP_UNABLE_TO_INITIATE_UPDATE,
         M::firmwareDeviceUnableToEnterUpdateMode,
         "NvidiaUpdate.1.4.FirmwareDeviceUnableToEnterUpdateMode",
         {"D"}},
        {PLDM_REQUEST_UPDATE,
         PLDM_FWUP_RETRY_REQUEST_UPDATE,
         M::firmwareUpdateRetryRequested,
         "NvidiaUpdate.1.4.FirmwareUpdateRetryRequested",
         {"D", "RequestUpdate"}},
        {PLDM_ACTIVATE_FIRMWARE,
         PLDM_FWUP_INCOMPLETE_UPDATE,
         M::firmwareDeviceUpdateIncomplete,
         "NvidiaUpdate.1.4.FirmwareDeviceUpdateIncomplete",
         {"D"}},
        {PLDM_ACTIVATE_FIRMWARE,
         PLDM_FWUP_SELF_CONTAINED_ACTIVATION_NOT_PERMITTED,
         M::selfContainedActivationNotPermitted,
         "NvidiaUpdate.1.4.SelfContainedActivationNotPermitted",
         {"D"}},
        {PLDM_PASS_COMPONENT_TABLE,
         PLDM_ERROR_NOT_READY,
         M::pldmCommandFailed,
         "NvidiaUpdate.1.4.PLDMCommandFailed",
         {"PassComponentTable", "D", "PLDM_ERROR_NOT_READY (0x04)"}},
    };
    for (const auto& c : cases)
    {
        SCOPED_TRACE(c.id);
        expectDiagnostic(
            commandFailure(c.command, FailureStage::completion, "D", c.code),
            c.message, c.id, c.args);
    }
}

TEST(CommandDiagnostics, ComponentResponsesUseSharedDefinitions)
{
    for (unsigned code = 0; code <= 0xFF; ++code)
    {
        const auto diagnostic =
            componentResponse(PLDM_PASS_COMPONENT_TABLE, "D", "C", "1.0",
                              static_cast<uint8_t>(code));
        if (code == PLDM_CRC_COMP_COMPARISON_STAMP_IDENTICAL ||
            code == PLDM_CRC_COMP_VER_STR_IDENTICAL)
        {
            // The device already runs this image: nothing to report.
            EXPECT_FALSE(diagnostic.message) << "code " << code;
        }
        else if (code == PLDM_CRC_COMP_NOT_SUPPORTED)
        {
            expectDiagnostic(diagnostic, M::componentImageNotSupported,
                             "NvidiaUpdate.1.4.ComponentImageNotSupported",
                             {"D", "C", "1.0"}, S::informational);
        }
        else if (code == PLDM_CRC_INCOMPLETE_COMP_IMAGE_SET)
        {
            expectDiagnostic(diagnostic, M::componentImageSetIncomplete,
                             "NvidiaUpdate.1.4.ComponentImageSetIncomplete",
                             {"D", "C"}, S::informational);
        }
        else
        {
            expectDiagnostic(diagnostic, M::pldmComponentResponseFailed,
                             "NvidiaUpdate.1.4.PLDMComponentResponseFailed",
                             {"D", "C", std::format("0x{:02X}", code)},
                             S::informational);
        }
    }
    expectDiagnostic(
        componentResponse(PLDM_UPDATE_COMPONENT, "D", "C", "1.0", 0xEF),
        M::componentUpdateRejected, "NvidiaUpdate.1.4.ComponentUpdateRejected",
        {"D", "C", "0xEF"});
    const auto incomplete =
        componentResponse(PLDM_UPDATE_COMPONENT, "D", "C", "1.0",
                          PLDM_CCRC_INCOMPLETE_COMP_IMAGE_SET);
    expectDiagnostic(incomplete, M::componentUpdateImageSetIncomplete,
                     "NvidiaUpdate.1.4.ComponentUpdateRejected",
                     {"D", "C", "INCOMPLETE_COMPONENT_IMAGE_SET (0x08)"});
    EXPECT_TRUE(
        getNvidiaUpdateMessageDefinition(*incomplete.message)
            ->resolution.starts_with("Verify that the firmware package"));
    expectDiagnostic(componentResponse(PLDM_UPDATE_COMPONENT, "D", "C", "1.0",
                                       fwUpdateBlocked),
                     M::componentUpdateBlocked,
                     "NvidiaUpdate.1.4.ComponentUpdateRejected",
                     {"D", "C", "fwUpdateBlocked (0xD0)"});
    EXPECT_EQ(
        getNvidiaUpdateMessageDefinition(M::componentUpdateBlocked)->resolution,
        "Reset AP to complete background copy operation and retry firmware update.");
}

TEST(CommandDiagnostics, StoredDiagnosticsOwnStringsAcrossCopiesAndMoves)
{
    CommandDiagnostic stored;
    {
        const std::string device(80, 'D');
        const std::string snapshot(90, 'A');
        const auto original = commandFailure(
            PLDM_REQUEST_UPDATE, FailureStage::decoding, device, -22, snapshot);
        auto copy = original;
        stored = std::move(copy);
    }
    expectDiagnostic(
        stored, M::pldmCommandDecodingFailed,
        "NvidiaUpdate.1.4.PLDMCommandDecodingFailed",
        {"RequestUpdate", std::string(80, 'D'), "-22", std::string(90, 'A')});
}

TEST(CommandDiagnostics, TimeoutMessagesKeepSeparateContracts)
{
    const auto existing =
        getNvidiaUpdateMessageDefinition(M::pldmCommandTimedOut);
    ASSERT_TRUE(existing);
    EXPECT_EQ(existing->messageId, "NvidiaUpdate.1.3.PLDMCommandTimedOut");
    EXPECT_EQ(nvidiaUpdateMessageArguments(
                  *existing, {.component = "C", .command = "GetStatus"}),
              (std::vector<std::string>{"GetStatus", "C"}));
    expectDiagnostic(
        commandFailure(PLDM_GET_STATUS, FailureStage::timeout, "D", 0),
        M::pldmCommandResponseTimedOut,
        "NvidiaUpdate.1.4.PLDMCommandResponseTimedOut", {"GetStatus", "D"});
}

TEST(CommandDiagnostics, ActivationDefinitionsKeepDeviceAndDetailOrder)
{
    struct Case
    {
        M message;
        const char* id;
    };
    for (const auto& c :
         {Case{M::selfContainedActivationTimedOut,
               "NvidiaUpdate.1.4.SelfContainedActivationTimedOut"},
          Case{M::selfContainedActivationStatusCheckFailed,
               "NvidiaUpdate.1.4.SelfContainedActivationStatusCheckFailed"},
          Case{M::selfContainedActivationFailed,
               "NvidiaUpdate.1.4.SelfContainedActivationFailed"}})
    {
        const auto definition = getNvidiaUpdateMessageDefinition(c.message);
        ASSERT_TRUE(definition);
        EXPECT_EQ(definition->messageId, c.id);
        EXPECT_EQ(definition->severity, S::critical);
        EXPECT_EQ(nvidiaUpdateMessageArguments(
                      *definition, {.device = "D", .reason = "detail"}),
                  (std::vector<std::string>{"D", "detail"}));
    }
}
#else
TEST(CommandDiagnostics, NvidiaDefinitionsAndLoggingStayDisabled)
{
    const auto diagnostic =
        commandFailure(PLDM_REQUEST_UPDATE, FailureStage::decoding, "D", -22);
    ASSERT_TRUE(diagnostic.message);
    EXPECT_FALSE(getNvidiaUpdateMessageDefinition(*diagnostic.message));
    EXPECT_EQ(diagnostic.messageFacts().reason, "-22");
    logCommandDiagnostic(diagnostic);
}
#endif

TEST(CommandDiagnostics, UnknownCommandKeepsHexadecimalName)
{
    const auto command = static_cast<pldm_firmware_update_commands>(0x7F);
    EXPECT_EQ(firmwareUpdateCommandName(command), "0x7F");
    EXPECT_EQ(
        commandFailure(command, FailureStage::encoding, "DeviceA", 0).command,
        "0x7F");
}

TEST(CommandDiagnostics, PacketSnapshotsAreBoundedAndRetainTruncationLength)
{
    EXPECT_EQ(packetBytes(std::span<const uint8_t>{}), "unavailable");
    EXPECT_EQ(packetBytes(nullptr, 5), "unavailable");
    const std::array<uint8_t, 4> bytes{0, 0xA, 0xAB, 0xFF};
    EXPECT_EQ(packetBytes(bytes), "00 0A AB FF");
    std::vector<uint8_t> large(4096, 0xAB);
    const auto text = packetBytes(large);
    EXPECT_EQ(text.size(),
              64U * 3U - 1U + std::string(" ... (4096 bytes total)").size());
    EXPECT_TRUE(text.ends_with(" ... (4096 bytes total)"));
    EXPECT_EQ(text.find(','), std::string::npos);
}

#ifdef OEM_NVIDIA
TEST(CommandDiagnostics, InventorySeverityOverrideAffectsOnlyOneEntry)
{
    auto& connection =
        pldm::utils::RecordingAsioConnectionProvider::getAsioConnection();
    connection->reset();
    CommandDiagnostic empty;
    logCommandDiagnostic(empty);
    EXPECT_TRUE(connection->loggingCalls.empty());
    const auto diagnostic = commandFailure(PLDM_QUERY_DEVICE_IDENTIFIERS,
                                           FailureStage::timeout, "D", 0);
    // Inventory supplies informational for untargeted and critical for explicit
    // targets.
    logCommandDiagnostic(diagnostic, LogLevel::Informational);
    logCommandDiagnostic(diagnostic, LogLevel::Critical);
    logCommandDiagnostic(diagnostic);
    const auto advisory =
        componentResponse(PLDM_PASS_COMPONENT_TABLE, "D", "C", "1", 0xEF);
    logCommandDiagnostic(advisory);
    ASSERT_EQ(connection->loggingCalls.size(), 4U);
    EXPECT_EQ(connection->loggingCalls[0].severity,
              "xyz.openbmc_project.Logging.Entry.Level.Informational");
    EXPECT_EQ(connection->loggingCalls[1].severity,
              "xyz.openbmc_project.Logging.Entry.Level.Critical");
    EXPECT_EQ(connection->loggingCalls[2].severity,
              "xyz.openbmc_project.Logging.Entry.Level.Critical");
    EXPECT_EQ(connection->loggingCalls[3].severity,
              "xyz.openbmc_project.Logging.Entry.Level.Informational");
    EXPECT_EQ(connection->loggingCalls[0].messageId,
              "NvidiaUpdate.1.4.PLDMCommandResponseTimedOut");
    EXPECT_EQ(
        connection->loggingCalls[0].additionalData.at("REDFISH_MESSAGE_ARGS"),
        "QueryDeviceIdentifiers,D");
    EXPECT_EQ(getNvidiaUpdateMessageDefinition(*diagnostic.message)->severity,
              S::critical);
    EXPECT_EQ(getNvidiaUpdateMessageDefinition(*advisory.message)->severity,
              S::informational);
}
#endif
} // namespace
} // namespace pldm::fw_update::diagnostics
