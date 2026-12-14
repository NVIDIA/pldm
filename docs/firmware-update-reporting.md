# Firmware-update reporting scope

## NVIDIA signature-header validation — scenario #94

The parser checks the signature-header version before selecting the
version-specific parser and validating its identifier and remaining fields.
An unsupported version is therefore reported as `SignatureHeaderVersionUnsupported`,
even if the identifier is also invalid. A supported version with an invalid
identifier, type, offset or size is reported as `SignatureHeaderMalformed`.

This ordering is deliberate for this reporting-only change. Scenario #94 does
not require a new detector or a change to validation precedence. Its example
assumes a supported signature-header version and an invalid identifier.

Changing validation order or accepting a previously rejected package requires
a separate behavior change.

## Scope and command commits

This change covers exactly 76 scenarios from the pending-entry audit: 71
unmarked entries and five partial entries (#94, #47, #120, #121 and #122).
These are reporting/documentation changes, not 76 new error detectors.

| Section | Scenario IDs | Count |
| --- | --- | ---: |
| PLDM Update Agent Checks | #97 | 1 |
| NVIDIA Signature Header Checks | #94 | 1 |
| QueryDeviceIdentifiers | #172, #21, #22, #63, #173, #174, #175 | 7 |
| GetFirmwareParameters | #176, #19, #20, #62, #177, #178, #179 | 7 |
| RequestUpdate | #11, #27, #28, #29, #31, #54, #98, #99, #100, #101, #180, #181, #182 | 13 |
| PassComponentTable | #183, #12, #55, #102, #103, #104, #105, #106, #184, #185, #186, #187 | 12 |
| UpdateComponent | #188, #13, #30, #36, #37, #189, #56, #107, #108, #109, #110, #190 | 12 |
| RequestFirmwareData and TransferComplete | #15 | 1 |
| VerifyComplete | #16, #47, #120, #121, #122 | 5 |
| ApplyComplete and Post-Apply GetStatus | #17, #23, #50, #51, #124, #125, #191 | 7 |
| ActivateFirmware and Live-Activation GetStatus | #192, #18, #193, #61, #126, #138, #194, #139, #140, #141 | 10 |

The remaining 21 audited entries are excluded: #52, #90, #91, #92, #14,
#32, #33, #38-40, #48, #49, #53 and #111-118. No new retry policy, target
selection, reset tolerance, poll interval, activation deadline or firmware
acceptance rule is introduced.

## Reporting decisions that differ from example messages

- #98: the current implementation does not automatically retry a device's
  RETRY_REQUEST_UPDATE completion code. The message reports the request for
  a retry without inventing attempt counts or delays. Decoder retries remain
  unchanged and are a separate mechanism.
- #185-187: nonzero PassComponentTable component responses remain advisory
  and the existing state machine continues. Their registry severity is OK,
  and the message explicitly says the update continues. The identical-image
  responses (0x01 and 0x0A) are not reported: every device returns them on a
  same-version update, and UpdateComponent reports the component if the
  device declines it.
- #27/#31: the same 0x8A result is reported generically. This change does not
  infer whether background copy, rate limiting or another prerequisite is
  responsible.
- #50/#51/#124/#125: symbolic and raw result values are retained. The cause
  uses nested parentheses instead of an internal comma so it remains one
  argument in the existing comma-delimited D-Bus message-argument transport.
- #140: unexpected states are reported as raw CurrentState, AuxState and
  AuxStateStatus values separated by semicolons for the same reason.
- #97 includes the same dedicated-message work proposed in PLDM !3324 and
  bmcweb !12510. The #52 severity change in those MRs is excluded here.

## Message transport and validation

Command diagnostics supplement existing errors rather than replacing failure
handling. Update-time inventory diagnostics inherit the existing severity:
untargeted endpoints are informational, while explicit targets and strict
pre-update validation retain their existing critical reporting. Normal
background discovery does not emit the new task diagnostics. Existing
non-NVIDIA logging is retained.

Device arguments use the entity-manager MCTP target name resolved through
`configured_by` (`targetNameForEid`), with `eid:<EID>` only when that name is
unavailable. Component arguments retain the component-identifier name mapping.
This applies to command diagnostics, activation failures, component-response
device arguments and duplicate-device-match reporting.

`error_handling.hpp` owns diagnostic IDs, resolutions, default severity and
argument order. Helpers classify failures and own runtime strings until logging.
Inventory severity overrides affect only the emitted entry. Encoder/decoder
returns are kept separate from firmware-device completion codes.

Packet snapshots contain at most 64 bytes plus the original byte count when
truncated. Request snapshots are captured before the requester takes ownership
of the request. No firmware-data hot-path instrumentation is added.

Local validation:

- Nine focused NVIDIA diagnostic tests and two non-NVIDIA tests pass. They
  cover all 256 component-response codes, bounded snapshots, signed local
  errors, stored-value lifetimes, message IDs and argument order, distinct
  timeout contracts and per-call severity overrides.
- Ten bmcweb registry tests pass against the generated registry and renderer.
- A local cross-repository test renders 1072 command/result/component-response
  combinations with matching IDs and argument counts and OK advisory severity.
- Eleven ARM OpenBMC toolchain syntax checks cover the four modified
  implementation files and seven affected test translation units.

The cached native CI image has older NVIDIA D-Bus headers and an nghttp2
version below current bmcweb requirements. The complete native unit suites
and hardware integration/fault-injection runs have not been executed locally.
The focused tests do not establish end-to-end hardware coverage of all 76
scenarios. Both runtime emission and matching bmcweb registry additions must
be included in the image.
