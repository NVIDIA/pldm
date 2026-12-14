# Firmware update (PLDM Type 5) review guidelines

These rules add to the repository `AGENTS.md` for this directory. pldmd is the
Update Agent (UA) of DSP0267 1.3.0, "the T5 spec".

## Regression (FW-RG)

- **FW-RG1 Before and after.** Flag an update-flow change that does not state
  the behavior before and after for each case it reaches: OnReset and Immediate
  apply time; Targets, ForceUpdate and pre-update validation; an FDP with
  downstream devices; non-PLDM and recovery images; an update after a failed or
  timed-out one; back-to-back updates; StartUpdate or Delete while Activating; a
  pldmd restart; an endpoint lost during an update. An FD-path change states its
  effect on downstream devices, and covers them or names the follow-up.

## Lifetime (FW-LT)

- **FW-LT1 Teardown.** Flag a request, timer or coroutine that can outlive its
  updater or state when the activation state is cleared, the Activation is
  deleted, a new StartUpdate begins, the update is canceled, the package timer
  expires, an endpoint is removed or a firmware inventory refresh fails.
- **FW-LT2 Discovery data.** Flag an updater that uses discovery data of the
  manager instead of a copy; refresh erases it during an update.
- **FW-LT3 Package data.** Flag package data or records, including
  `variable_field` data in the mapped package, that can go away before every
  updater and Item Updater job ends.
- **FW-LT4 One updater per EID.** Flag two updaters for one EID, FDP and
  downstream jobs that run in parallel, an updater destroyed while its
  coroutines run, and detached update work whose top-level catch does not fail
  the update.
- **FW-LT5 Order.** Flag work whose callback can run inline before Activating is
  written, an activation that does not start from Ready, and code after a call
  that destroys its owner.
- **FW-LT6 No blocking.** Flag a blocking call on the update path; it stalls
  RequestFirmwareData for every device.

## Completion and timers (FW-CP)

- **FW-CP1 Completion once.** Flag a device job or component that can report
  completion twice, from two layers, or never on an error exit (the task stays
  Running until the package timeout); a stale completion that is not dropped; an
  updater erased from its own callback.
- **FW-CP2 A timer on every wait.** Flag an FD wait without a running timer:
  UpdateComponent to the first RequestFirmwareData, between chunks, after the
  last chunk, until VerifyComplete and ApplyComplete, and after an early
  TransferComplete. Flag a timer armed outside its state, a callback that acts
  in another state, and a timer not stopped on exit or before the next phase.
- **FW-CP3 Response values.** Flag a ComponentResponse or
  ComponentCompatibilityResponse value that does not advance or complete the
  component with a message that gives the reason. An unknown value fails it.
- **FW-CP4 Fallback timers.** Flag a fallback timer that repeats an action of
  the failure path.
- **FW-CP5 Timeout and progress.** Flag a package timeout below the slowest
  device or Item Updater update, and progress at 100 before the terminal state.

## T5 spec rules (T5)

Flag a violation of a "shall". Do not flag a choice that the spec allows with
"should" or "may" as a spec violation; for a "should", you may ask for the
reason. Where a rule says that pldm requires more than the spec (marked pldm),
flag a violation as a pldm rule, not as a spec violation. Cite the spec section.

- **T5-0 OEM and vendor codes.** Do not flag a completion code or result value
  that the spec does not list, such as an OEM code or a vendor-defined value, as
  a spec violation, also when pldm returns it. A known code may get its own
  handling and message, with NVIDIA codes behind the OEM option. An unknown code
  fails the step with its value in the message.

### Timers (Table 2)

A timer never fires before its minimum, and fires by its maximum when it has
one. With no maximum, a longer wait is valid.

- **T5-TM1 UA_T2, 60 to 90 s.** Cancel the component when the FD sends no
  expected transfer command for this long.
- **T5-TM2 UA_T6, at least 600 s.** For an FD that reports ProgressPercent 0x65,
  flag a cancel sooner while the UA waits for TransferComplete, VerifyComplete
  or ApplyComplete. Count from the last exchange with the FD, not from the start
  of the component.
- **T5-TM3 UA_T3, at least 180 s.** An FD that reports progress in DOWNLOAD,
  VERIFY or APPLY (12.12) may be canceled after its ProgressPercent stays
  unchanged this long; flag a cancel sooner.
- **T5-TM4 UA_T1, 0.5 to 5 s.** Resend a cancel after BUSY_IN_BACKGROUND within
  this window (shall).
- **T5-TM5 UA_T4, 1 to 5 s.** Resend RequestUpdate or
  RequestDownstreamDeviceUpdate after RETRY_REQUEST_UPDATE after this delay
  (should).
- **T5-TM6 UA_T5, 1 to 5 s.** Wait this long for a GetPackageData that the FD
  announced, then send CancelUpdate (shall).
- **T5-TM7 UAFD_T1.** Try at least three times when a response asks for a retry.
- **T5-TM8 FD_T1, 60 to 120 s.** The FD leaves update mode when a command or a
  response that it expects from the UA does not arrive in this time (Table 15).
  Flag UA work that can take 60 s while the FD waits for the UA.
- **T5-TM9 Estimated times.** Start no Table 2 timer until an estimate from the
  FD has elapsed: UpdateComponent, ActivateFirmware and
  ActivatePendingComponentImage(Set) (should). The UpdateComponent estimate is
  preparation time, and the FD may request data before it elapses: flag a
  component failed when the estimate elapses, with no UA_T2 after it (12.5). The
  activation estimates are the maximum activation time (12.11, 12.15, 12.16): a
  GetStatus wait that ends at the estimate is valid, and so is a longer one.

### Commands

- **T5-1 States.** Flag a command sent in a known FD state where the spec does
  not define it (see the table). Reply COMMAND_NOT_EXPECTED to an FD command out
  of sequence.
- **T5-2 RequestUpdate (12.1, 12.17).** UNABLE_TO_INITIATE_UPDATE: the FD stays
  in IDLE; fail the device, no cancel is needed. RETRY_REQUEST_UPDATE: the FD
  stays in IDLE; resend after UA_T4 (should). ALREADY_IN_UPDATE_MODE: the UA may
  send CancelUpdate and then retry, or fail the device with a message. No
  response: the FD can be in update mode, so CancelUpdate is valid.
- **T5-3 GetPackageData (12.2).** When the FD announced GetPackageData, the UA
  should hold PassComponentTable until the package data transfer ends, and
  cancel the update after PACKAGE_DATA_ERROR.
- **T5-4 PassComponentTable (12.4).** Pass every applicable component in
  ascending index order, with the correct TransferFlag (shall).
- **T5-5 Force (Tables 30, 31).** The force bit overrides only identical or
  lower stamps or version strings (0x01, 0x02, 0x0A, 0x0B). Flag it when neither
  ForceUpdate nor the ComponentOptions of the component asks for it (pldm). Do
  not flag a forced component that fails for another code, such as 0x07 (blocked
  downgrade), or for missing force support.
- **T5-6 RequestFirmwareData (12.6).** The offset is relative to the component.
  The UA shall reply INVALID_TRANSFER_LENGTH unless 32 <= Length <= the
  MaximumTransferSize sent; DATA_OUT_OF_RANGE with no data when Offset + Length
  exceeds ComponentImageSize + 32 (compute it without overflow) or when Offset
  is at or past the end of the image (Table 1); otherwise exactly Length bytes,
  zero-padded. It shall serve any valid offset, also out of order and repeated,
  and support at least 1 outstanding request (serve as many as it advertised).
  Reply CANCEL_PENDING after a cancel. Answer outstanding requests before
  CancelUpdateComponent when possible (should). RETRY_REQUEST_FW_DATA is valid
  when the data is not available yet.
- **T5-7 Completion commands (12.7 to 12.9).** Reply success to an in-sequence
  TransferComplete, VerifyComplete or ApplyComplete that reports a failure, then
  handle it. Advance the sequence state in every handler. Send the response
  before work the FD must see, such as GetStatus after ApplyComplete. After a
  failed TransferComplete or VerifyComplete, send CancelUpdateComponent (shall);
  after a failed ApplyComplete, the FD stays in APPLY.
- **T5-8 APPLY after ApplyComplete.** Flag a cancel when GetStatus still reports
  APPLY with success; accept it or retry GetStatus within the timer.
- **T5-9 Results (Tables 35 to 37).** ApplyResult 0x00 and 0x01 succeed; after
  0x01, use ComponentActivationMethodsModification. ApplyResult 0x0B: the FD
  requests CancelUpdate and a new transfer; restart, or fail with a message that
  a new transfer is needed. Flag a result value without a specific message or a
  named catch-all (pldm). Do not flag a vendor value (TransferResult 0x70 to
  0x8F, VerifyResult 0x90 to 0xAF, ApplyResult 0xB0 to 0xCF) with its own
  message or a vendor-defined message that shows the value.
- **T5-10 ActivateFirmware (12.11).** Flag ActivateFirmware with no applied
  component, and a missing ActivateFirmware when one was applied. Flag a
  self-contained request when no applied component supports it (it must be
  False) or the update did not ask for it (Immediate apply time or the package
  activation method; pldm), and ACTIVATION_NOT_REQUIRED handled as a failure.
  INCOMPLETE_UPDATE and SELF_CONTAINED_ACTIVATION_NOT_PERMITTED leave the FD in
  READY XFER. Flag a missing GetStatus response during a self-contained
  activation, before the estimate, handled as a failure. IDLE with AuxState 4
  means the activation failed.
- **T5-11 Cancel (12.13, 12.14).** Flag CancelUpdateComponent in a known state
  other than DOWNLOAD, VERIFY or APPLY. CancelUpdate is defined in LEARN
  COMPONENTS, READY XFER, DOWNLOAD, VERIFY and APPLY, not in ACTIVATE (Table
  15); NOT_IN_UPDATE_MODE in reply to it means the FD has already left update
  mode. The spec strongly recommends canceling only when the update cannot
  continue (should).
- **T5-12 Early end (7.4).** Flag an early end after RequestUpdate succeeds
  without CancelUpdate while the FD can be in LEARN COMPONENTS, READY XFER,
  DOWNLOAD, VERIFY or APPLY: an FD or package timeout, a transfer, verify or
  apply failure that ends the update, an ActivateFirmware error or missing
  response, an Activation Delete. The spec allows the cancel (may); pldm
  requires it, because the FD otherwise stays in update mode until FD_T1
  expires, and the next RequestUpdate can get ALREADY_IN_UPDATE_MODE. No
  CancelUpdate is needed after ActivateFirmware succeeds or after the FD reports
  IDLE, such as AuxState 4.
- **T5-13 Matching (8.1, 8.2).** Select the first device ID record (pldm; 8.1
  says the UA can), in package order, whose descriptors all match; extra device
  descriptors and one matching value of several still match. Flag a device
  failed because a later record also matches; log and skip that record.

### Conformance table

"UA replies" marks a command that the FD sends. The codes add to the PLDM base
codes and any OEM codes (T5-0).

| Command                                                         | Sent by | FD state                                              | Completion codes                                                                                                                   | Timers                     | Section      |
| --------------------------------------------------------------- | ------- | ----------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------- | -------------------------- | ------------ |
| RequestUpdate, RequestDownstreamDeviceUpdate                    | UA      | IDLE                                                  | ALREADY_IN_UPDATE_MODE, UNABLE_TO_INITIATE_UPDATE, RETRY_REQUEST_UPDATE                                                            | UA_T4, UA_T5, UAFD_T1      | 12.1, 12.17  |
| GetPackageData                                                  | FD      | LEARN COMPONENTS                                      | UA replies COMMAND_NOT_EXPECTED, NO_PACKAGE_DATA, INVALID_TRANSFER_HANDLE, INVALID_TRANSFER_OPERATION_FLAG                         | UA_T5                      | 12.2         |
| PassComponentTable                                              | UA      | LEARN COMPONENTS                                      | NOT_IN_UPDATE_MODE, INVALID_STATE_FOR_COMMAND, PACKAGE_DATA_ERROR                                                                  | FD_T1                      | 12.4         |
| UpdateComponent                                                 | UA      | READY XFER                                            | NOT_IN_UPDATE_MODE, INVALID_STATE_FOR_COMMAND                                                                                      | Estimated time, then UA_T2 | 12.5         |
| RequestFirmwareData                                             | FD      | DOWNLOAD                                              | UA replies INVALID_TRANSFER_LENGTH, DATA_OUT_OF_RANGE, COMMAND_NOT_EXPECTED, RETRY_REQUEST_FW_DATA, CANCEL_PENDING                 | UA_T2                      | 12.6         |
| TransferComplete                                                | FD      | DOWNLOAD                                              | UA replies COMMAND_NOT_EXPECTED                                                                                                    | UA_T2, then UA_T6 or UA_T3 | 12.7         |
| VerifyComplete                                                  | FD      | VERIFY                                                | UA replies COMMAND_NOT_EXPECTED                                                                                                    | UA_T6 or UA_T3             | 12.8         |
| ApplyComplete                                                   | FD      | APPLY                                                 | UA replies COMMAND_NOT_EXPECTED                                                                                                    | UA_T6 or UA_T3             | 12.9         |
| ActivateFirmware                                                | UA      | READY XFER                                            | NOT_IN_UPDATE_MODE, INVALID_STATE_FOR_COMMAND, INCOMPLETE_UPDATE, ACTIVATION_NOT_REQUIRED, SELF_CONTAINED_ACTIVATION_NOT_PERMITTED | Estimated time             | 12.11        |
| GetStatus                                                       | UA      | Any                                                   | None                                                                                                                               | UA_T3                      | 12.12        |
| CancelUpdateComponent                                           | UA      | DOWNLOAD, VERIFY, APPLY                               | NOT_IN_UPDATE_MODE, BUSY_IN_BACKGROUND, INVALID_STATE_FOR_COMMAND                                                                  | UA_T1, UAFD_T1             | 12.13        |
| CancelUpdate                                                    | UA      | LEARN COMPONENTS, READY XFER, DOWNLOAD, VERIFY, APPLY | NOT_IN_UPDATE_MODE, BUSY_IN_BACKGROUND                                                                                             | UA_T1, UAFD_T1             | 12.14        |
| ActivatePendingComponentImageSet, ActivatePendingComponentImage | UA      | IDLE                                                  | INVALID_STATE_FOR_COMMAND, ACTIVATION_NOT_REQUIRED, ACTIVATE_PENDING_IMAGE_NOT_PERMITTED                                           | Estimated time             | 12.15, 12.16 |

## Final state and messages (FW-MS)

- **FW-MS1 One final state.** Flag code other than the final publish (after the
  logs flush) that sets the Activation to Active or Failed or the progress to
  100; an overwritten terminal state; "nothing updated" that ends Active;
  ActivationBlocksTransition missing during activation; ActivationProgress or
  ActivationBlocksTransition left after a terminal state, including cancel and
  timeout.
- **FW-MS2 Partial success.** When one component fails and another is applied,
  flag an update that does not activate the applied component, ends as a full
  success, or lacks the specific message of each failed component.
- **FW-MS3 Device error as cause.** Flag a failure that ignores errors that the
  device reported through the DeviceStatus service (map known message IDs, keep
  a catch-all and the Resolution of the producer). Without them, raise one
  specific outcome message (TransferFailed, VerificationFailed, ApplyFailed,
  ActivateFailed or one NvidiaUpdate message), never a generic timeout.
- **FW-MS4 Skipped devices.** Flag a skip, exclusion or rejection without one
  message that names the device or component and the real reason, never a
  placeholder value.
- **FW-MS5 Plumbing.** Flag a message not raised through the shared firmware
  update log helper, and a new message ID without its argument order and
  severity in the shared table.
- **FW-MS6 Content.** Flag empty arguments or Resolution; commas in free-form
  arguments (bmcweb splits on them); Critical for a device not in Targets or
  pre-update validation, or where the update continues; a name other than the
  firmware inventory component name; a downstream message that names the FDP or
  the job.
- **FW-MS7 Choice.** Flag different Resolution text for similar errors, a
  registry bump without a new registry, InternalError where a named cause fits
  (decode, timeout, transport), and a failed StartUpdate without a specific
  error for bmcweb.
- **FW-MS8 Identical and forced images.** Flag an identical image without
  ForceUpdate that does not end Completed with one informational message. A
  forced component that the FD still rejects, such as a blocked downgrade, fails
  with a message that gives the reason; flag it when it does not fail or the
  message is missing.
- **FW-MS9 Visible changes.** Flag a changed MessageId, severity or summary log
  without its impact on customer and test scripts; prefer a new platform
  generation for new behavior.
- **FW-MS10 Failure state.** Flag a helper used from several states that assumes
  one failure state; pass the state in.

## Inventory and configuration (FW-IN)

- **FW-IN1 FD objects stay.** Flag an FD software object removed with its
  endpoint or registered again instead of refreshed, a downstream object kept
  after its module is unplugged, and a downstream refresh that changes more than
  the version.
- **FW-IN2 Associations.** Flag a firmware inventory object without the
  Updateable association or, when known, the device inventory association
  (RelatedItems); a name not from EM; a Manufacturer unlike the mockup.
- **FW-IN3 Other owners.** Flag an object for a component that another service
  owns or already publishes, a write of a device inventory property such as SKU
  (the NSM daemon owns them), and a property that phosphor-dbus-interfaces does
  not define.
- **FW-IN4 EIDs.** Flag more than one EID per UUID in the discovery data, and a
  path to an EID without the entity-manager exclusion check.
- **FW-IN5 Per component.** Flag coverage, exclusion or configuration checks per
  EID; one EID can carry several components, such as a controller and its RoT.
- **FW-IN6 Names are API.** Flag a changed component name: Redfish Targets and
  recovery configs match the names.
- **FW-IN7 Matching input.** Flag package matching without a descriptor refresh
  of every configured endpoint, and a configured device that was not discovered
  and does not fail with a message.
- **FW-IN8 Optional config file.** Flag a gate that denies an update when the
  optional configuration file is missing, corrupt or has no entry (bundle
  signing decides), and a file parsed more than once.
- **FW-IN9 Downstream order.** Flag downstream jobs out of package
  component-image order, and one downstream failure that ends the task early.

## Ownership, naming and logs (FW-OW)

- **FW-OW1 Non-PLDM work.** Flag non-PLDM work in pldm: image lifetime and
  cleanup, recovery properties and non-PLDM interfaces (Item Updaters), device
  health (DeviceStatus service), RoT chassis objects (entity-manager). Flag a
  PLDM-only feature that changes the non-PLDM flow.
- **FW-OW2 Package and refresh.** Flag an extra in-memory copy of the mapped
  package, and retries on the inventory refresh path other than the request
  handler retry and the retries that a response asks for (UAFD_T1).
- **FW-OW3 Non-OEM builds.** pldm ships with the OEM option; flag non-OEM
  behavior only when it loses Redfish messages.
- **FW-OW4 Names.** Flag Redfish words such as Targets in internal names.
- **FW-OW5 Logs.** Flag an unexpected path that does not log the state (also
  with debug logging off), per-chunk logs outside debug logging, refresh-path
  logs above info, several units in one log line, and T5 command names in
  user-facing logs.

## Tests (FW-TS)

- **FW-TS1 Update flow.** Flag an update-flow fix whose test does not drive the
  failure and assert the message IDs, severities, one device completion and the
  final Activation state.
- **FW-TS2 Inventory and discovery.** Flag a firmware inventory or discovery fix
  whose test does not assert the D-Bus objects and properties that it changes.
- **FW-TS3 Completion codes.** Flag a changed T5 command handler without a
  negative test for each completion code or result value it adds or changes.
- **FW-TS4 Build.** Flag a new source file missing from the pldmd or unit-test
  build.
