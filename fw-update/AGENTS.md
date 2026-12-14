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
