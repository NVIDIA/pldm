# pldm review guidelines

Rules for all pldm code; an `AGENTS.md` in a subdirectory adds its own. Cite the
rule ID in a finding. When you write code, follow these rules and avoid what
they flag.

- In a review, flag new or changed code. The rules also apply to existing code,
  which can be wrong too.
- Name the flow, device or platform that reaches a finding, and the behavior
  before and after the change. With no real trigger, call it latent and ask a
  question.
- Do not flag what the OpenBMC guidelines and C++ best practices accept, such as
  documentation, names or a safer check, also in nearby code. Ask to move an
  unrelated one to its own commit.
- The rules name no pldm function, type, variable or file, only external
  contracts (PLDM specs, D-Bus, Redfish, libpldm, sdbusplus, stdexec). Keep it
  so, and update a rule in the same MR that changes its behavior on purpose.

pldmd runs MCTP discovery, Type 2, Type 5 and the responder on one sd-event
loop: a stall or an escaped exception stops all of them. The EV rules do not
apply to other programs, such as pldmtool.

## Event loop and async (EV)

- **EV1 No ObjectMapper call at startup.** Flag `GetSubTree`, `GetSubTreePaths`,
  `GetObject` or `GetAncestors`, direct or through a helper, at BMC boot, pldmd
  restart or MCTP discovery; ObjectMapper is busy and the call times out.
  Resolution: the signal payload, or one `GetManagedObjects` on the owning
  service, cached.
- **EV2 No ObjectMapper call per item.** Flag one per endpoint, record or
  property on the firmware inventory refresh or update path; one call before the
  loop at most.
- **EV3 Methods reply at once.** Flag a D-Bus method of pldmd that holds its
  reply during long work; report through an Activation or progress object. Throw
  generated phosphor-dbus-interfaces errors, not string errors.
- **EV4 No polling.** Flag polling or retries for an object of another service.
  Resolution: install the `InterfacesAdded` match, then check once whether the
  object already exists (on the owning service, not ObjectMapper at startup),
  then arm one timeout. Flag a wait on the signal alone when the object can
  exist before the match. Flag a write of an unchanged value to a property of
  another service, and repeated reads of its static properties.
- **EV5 Callback lifetime.** Flag a handler, timer, deferred call or coroutine
  that holds `this`, a reference, a pointer or an iterator into an object that
  can be destroyed first.
- **EV6 Coroutines.** Flag capturing coroutine lambdas, reference or view
  parameters that the caller does not await at once, a missing state or result
  check after `co_await`, and an `exec::task` that is never awaited or spawned.
- **EV7 Blocking to async.** Flag caller branches on the result left outside the
  completion, follow-on work started before success, and consumers that do not
  wait for the result.
- **EV8 Detached work.** Prefer spawning on an `exec::async_scope` with
  `request_stop()` at teardown over `exec::start_detached`. Flag detached work
  without a top-level catch, and `stdexec::sync_wait` on work that needs the
  loop. Do not flag a wait on work that has finished, for example at teardown.
- **EV9 Short lambdas.** Flag a lambda passed to stdexec (`then`, `let_value`,
  `upon_error`), asio or sdbusplus that is over about 10 lines; use a named
  function.

## Exceptions (EX)

- **EX1 Callbacks catch.** Flag a D-Bus call in a signal callback, timer
  callback or detached work without a catch of `sdbusplus::exception_t` and
  `std::system_error` that logs with context.
- **EX2 Typed variants.** Flag raw `std::get` or `.at()` on D-Bus or
  entity-manager variants; use accessors that return `std::optional`.
- **EX3 Request boundary.** At the PLDM request boundary, flag a missing catch,
  a catch that does not log, a missing error completion code reply, and a
  rethrow.

## Requests and libpldm (RQ)

- **RQ1 Instance IDs.** The caller frees an instance ID only when encoding
  fails; after a send, the requester frees it. Flag a double free.
- **RQ2 Request exits.** Flag an exit (response, expiry, send failure, cancel)
  that does not free the instance ID once, call the handler once and release the
  next request to that EID.
- **RQ3 Matching (DSP0240 1.2.1, 8.3, 8.4.2).** Match a response on the EID,
  PLDM type, command and instance ID, not the command alone. Drop a response
  whose instance ID matches no outstanding request, or whose PLDM type or
  command does not match that request.
- **RQ4 Retries (DSP0240 1.2.1, Table 6).** The request handler resends a
  request, with the same instance ID, when no response arrives within the
  response time-out, up to the configured retry count. It does not retry an
  ERROR_NOT_READY response: it passes it to the caller, and a caller that
  retries waits at least PT5 (250 ms). A non-idempotent command ends its retries
  before a new instance ID (shall). Flag a retry on top of the handler retry
  without a reason that the handler retry does not cover, and new retry values
  without a source (spec, build option, measured data). Table 6 gives at least
  two retries within PT3 (6 s) and a response time-out (PT2) of 300 ms to 4.8 s.
- **RQ5 Decode checks.** Flag a missing rc or completion code check (`if (rc)`,
  also after `foreach_pldm_*`), fields read after a failed completion code,
  `variable_field` data that outlives its buffer, and `reinterpret_cast` to
  packed structs.
- **RQ6 OEM codes.** Do not flag an OEM or other unlisted completion code as a
  spec violation. A known OEM code may get its own handling, with NVIDIA codes
  behind the OEM option. Flag an unknown code that is not an error with its
  value logged.
- **RQ7 Untrusted lengths.** Flag a length, count, offset or index from a
  package, device or PDR used before a check against the bytes received, an
  offset plus size that can overflow, and a build option that skips the check.
- **RQ8 libpldm.** Flag deprecated APIs, wrong payload lengths, a negative errno
  on the wire or D-Bus, local copies of libpldm constants or enums, and pldm
  workarounds for libpldm gaps. Before a new check, confirm that libpldm or the
  caller does not already guarantee it.
- **RQ9 Optional commands.** Flag a probe that does not tell
  `PLDM_ERROR_UNSUPPORTED_PLDM_CMD` from a transport failure.

## MCTP endpoint discovery (DI)

- **DI1 Both managers.** Flag a discovery change that does not state its effect
  on both the firmware update and platform managers.
- **DI2 Every path.** Flag a check, such as the empty UUID check, missing from
  one path: startup scan, `InterfacesAdded`, mctpreactor `configured_by`,
  removal. Prefer one shared path.
- **DI3 Cases.** Flag a discovery change that does not state what happens on
  Degraded to Available, with several EIDs per UUID, and when the same flow
  starts twice at once.
- **DI4 Signal payload.** Flag a D-Bus call for a property in the payload, a
  `Get` per property instead of one `GetAll`, an ObjectMapper lookup, and an
  `InterfacesRemoved` handler that ignores the payload and cache. An unknown
  `Connectivity` means not available.
- **DI5 Startup scan.** Flag a failed startup scan without a bounded-backoff
  retry on a timer (not a sleep on the event loop), and an empty or partial
  endpoint list handed on as complete. This retry is not a finding under EV4 or
  SC4.
- **DI6 Removal.** Flag an endpoint dropped for good after a transient failure,
  removal that misses a consumer, per-EID caches not erased, and rebuilt per-EID
  data (refresh, configuration change, EID reuse) without erasing the old entry
  first, also when the new result is empty.
- **DI7 Re-discovery.** Flag re-discovery that creates D-Bus objects again
  instead of updating them.

## Platform configuration (PC)

- **PC1 Run-time data.** Flag a new build option, `#ifdef`, platform or machine
  name, or hardcoded name, kind or ID table for platform differences; read
  entity-manager (EM) at run time. Do not flag a feature switch whose default
  keeps today's behavior.
- **PC2 Porting MRs.** Flag a porting or EM-configuration MR that changes
  platforms without its new record, does not list each behavior change with its
  diff, or adds a default for all platforms without an opt-in.
- **PC3 EM records.** Flag a new or changed EM record without its schema or
  invalid-record behavior, and a new property missing from the example
  configuration and the configuration document in the same MR.
- **PC4 Read EM once.** Flag EM reads per lookup and derived data built per EID;
  read once, cache and update from signals.
- **PC5 Parsing.** Flag a malformed or partial entry used instead of rejected, a
  number without a range check (an EID is 8-bit), "invalid" logged as "absent",
  and a name compared with a path. EM publishes numeric strings as integers.

## Ownership and scope (SC)

- **SC1 Real trigger.** Flag a new check, guard, retry or catch without a
  reachable trigger; device, D-Bus and configuration data are always triggers.
  Flag removed defensive code that guards against a failure seen before, and do
  not ask to remove such code.
- **SC2 Removed behavior.** Flag removed, reverted or reordered behavior without
  where it went or why no flow needs it; check the history for why it was added.
- **SC3 Similar places.** Flag a fix that does not fix and list the similar
  places, such as other T5 completion commands, discovery paths or messages.
- **SC4 Slow services.** Flag retries around an unresponsive D-Bus service; fix
  the service and make the call async.
- **SC5 Reuse.** Flag parallel copies of maps, helpers or constants, a
  non-trivial block written twice, and hand-rolled standard library or Boost
  code.
- **SC6 Leftovers.** Flag code, includes and tests left unused, and missing
  includes.
- **SC7 Parsing apart.** Flag configuration or EM parsing inside the update or
  discovery flow.
- **SC8 Build options.** Flag error or Redfish paths that break with a build
  option that a shipped platform turns off.
- **SC9 Type 2 and Type 5.** Flag a commit that mixes them; each needs its
  owner's approval.
- **SC10 Coverage MRs.** Flag production changes made only for tests, tests that
  bypass the production caller, and fixes that the commit message does not call
  out. Do not flag a test seam that uses the injection pattern of the repository
  with no behavior change.
- **SC11 NVIDIA code.** Flag NVIDIA-only codes or messages outside the OEM
  option, new NVIDIA-only logic outside `nvidia_` files, unused NVIDIA
  dependencies in files shared with upstream, and fixes to shared code that do
  not go upstream.

## Naming, comments and logs (NL)

- **NL1 Names.** Flag vague names (temp, terminal), a bare "inventory" (say
  firmware or device), two terms for one concept, raw types in shared structures
  without an alias in the common types header, and plain types not passed by
  value.
- **NL2 Comments.** Comments state the current invariant. Flag comments that
  repeat the code or describe previous behavior, bug IDs or Jira keys (pldm is
  public; they go in the commit message), new declarations without the Doxygen
  tags that their neighbors have, and work-in-progress notes in documents or
  build files. Doxygen states what the code cannot show, such as a no-match
  return value or the meaning of each bool.
- **NL3 Logs.** Flag unexpected paths that do not log the state, failed async
  D-Bus calls without an error log, error logs per request, poll or chunk for
  expected conditions, a failure logged twice, a lost retry error, and lines
  unlike the file (a readable sentence, lg2 fields, a completion code by name
  and value).
- **NL4 Transport-error messages.** For code that raises, or decides whether to
  raise, a firmware update Redfish message for an MCTP transport error: flag a
  firmware update command that fails on a transport error after its last retry
  with no transport-error message (unless the device already reported errors
  through the DeviceStatus service) or with more than one; the outcome message
  of the update is separate. Flag severity Critical for a device that is not in
  Targets or pre-update validation, or on a path where the update continues, and
  no unit test that asserts the message ID and the severity.

## Tests (TS)

- **TS1 Failing test.** Flag a behavior fix without a unit test that fails
  before the change.
- **TS2 Real coverage.** Flag a test of a one-line helper claimed as coverage of
  its callers.
- **TS3 Coverage kept.** Flag lower coverage when tests are replaced or removed,
  and a timing race without a deterministic test.
