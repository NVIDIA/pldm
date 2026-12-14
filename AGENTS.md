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
