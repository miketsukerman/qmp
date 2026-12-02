# Changelog

All notable changes to qmp are recorded here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and the project follows
[Semantic Versioning](https://semver.org/spec/v2.0.0.html) as set out in
[ADR-011](docs/DECISIONS.md) and the [Versioning](README.md#versioning) section of the README.

One version covers the runtime (`libqmp`), the generator (`protoc-gen-qmp`) and `qmpctl`.
Each release also states its wire-protocol and reflection versions: two processes can talk
when their wire versions are equal, whatever their product versions are.

While the version is 0.y.z, a breaking change bumps the minor number.

## [Unreleased]

## [0.4.3] - 2026-12-02

Wire version 1 · reflection version 1

### Fixed
- QNX transport: a thread that called `qmp_client_poll()` lost its priority. Receiving a
  topic notification moved the thread to the pulse's priority, and it stayed there, so a
  control loop set to priority 30 made every later call at priority 10 and the server
  inherited 10. The client's notification channel is now created with
  `_NTO_CHF_FIXED_PRIORITY`: the polling thread keeps the priority the application gave it.
  `qmp_joint_control` checks this at its end and `scripts/target-demo.sh` fails without it.
  Found on the Raspberry Pi 5 by
  [qmp-brake-by-wire](https://github.com/miketsukerman/qmp-brake-by-wire), whose actuator
  reports the priority each handler ran at.

## [0.4.2] - 2026-12-02

Wire version 1 · reflection version 1

### Fixed
- `fake` transport: after a server restart and `qmp_client_reconnect()`, every
  `qmp_client_poll()` that found nothing to deliver returned `ESRCH` and marked the client
  disconnected again, because the notification channel kept the old server's death. A
  successful resubscription now clears it. Found by the self-test of
  [qmp-brake-by-wire](https://github.com/miketsukerman/qmp-brake-by-wire), which runs three
  services in one process on this transport. The native QNX transport and `uds` were not
  affected.

## [0.4.1] - 2026-12-02

Wire version 1 · reflection version 1

qmp can be used from another project. No change to the runtime, the generated code or the
wire protocol.

### Fixed
- `qmp_add_service()` found the generator, `idl/` and the uProtocol protos through
  `PROJECT_SOURCE_DIR`, which names the calling project. A project that added qmp with
  `add_subdirectory()` could not generate a service. The paths are now relative to
  `QmpCodegen.cmake` itself.

### Added
- As a subproject (`add_subdirectory()` of a git submodule or a FetchContent checkout) qmp
  builds only the library and `qmpctl`: `QMP_BUILD_TESTS` and `QMP_BUILD_EXAMPLES` default
  to `OFF` there.
- Install rules and a CMake package: `cmake --install` puts the library, the headers,
  `qmpctl`, the generator and the protos under the prefix, and `find_package(qmp)` gives
  `qmp::qmp`, `qmp_add_service()` and `qmp_set_warnings()`. `QMP_INSTALL=OFF` turns the
  rules off; it is the default for a subproject.
- `examples/external`: a project outside the qmp build that generates a service of its own.
  `scripts/check-external.sh` builds and runs it both ways (subproject and installed
  package); CI runs the script.

## [0.4.0] - 2026-11-29

Wire version 1 · reflection version 1

The three review findings that change an interface. Generated code must be regenerated
(the generated header refuses to compile against another minor version); 0.3.x and 0.4.0
processes still talk to each other, the wire protocol is unchanged.

### Changed
- `qmp_client_subscribe()` returns `EEXIST` when the client already subscribes to the
  topic. One subscription per topic and client; another client, or the same topic after
  unsubscribing, is fine.
- Generated client stubs bounds-check what the server sent: a reply whose string length or
  repeated count exceeds its bound returns `EPROTO`, and such a topic sample is dropped
  instead of being handed to the callback. Until now only the server checked its input.
- `qmp_transport_t` has one more, optional entry at its end, `release_client`. The server
  core calls it after it dropped a disconnected client's subscriptions and parked requests,
  and only then does the QNX transport call `ConnectDetach`. Before, the scoid could be
  given to a new client while the old one's state was still being dropped. Out-of-tree
  transports must add the member (`NULL` is fine).

### Removed
- The `on_cancel` and `on_client_gone` members of generated ops tables. They were never
  called; use the callbacks in `qmp_server_cfg_t`.

## [0.3.16] - 2026-11-29

Wire version 1 · reflection version 1

### Added
- Fuzzing: libFuzzer targets `qmp_fuzz_dispatch` (a received message into the server's
  dispatch), `qmp_fuzz_hdr` (header validation) and `qmp_fuzz_qmpctl` (reflection parser
  and JSON codec), the `host-fuzz` preset, `scripts/fuzz.sh`, and a CI job that runs each
  target for 60 s.

- README: language bindings, uProtocol compatibility statement, limitations and roadmap.
  Codelab 06 on the C++ bindings. `docs/VERIFY.md` has no open entry left (V-UP-005 and
  V-UP-008 settled against the pinned specification).

### Fixed
- `qmpctl`: a `float` field holding the largest finite value was printed as
  `3.4028235e+38` and that text was then refused as "out of range for float" when passed
  back to `call`. Found by the fuzzer.

## [0.3.15] - 2026-11-29

Wire version 1 · reflection version 1

### Added
- C++17 layer. `include/qmp/cpp/qmp.hpp` (header-only, no exceptions, no heap):
  `qmp::Status`, `Result<T>`, `Client`, `Server`, `Subscription<T>`, `Callback`, `Request`.
  `protoc-gen-qmp` now also emits `<stem>.qmp.hpp` with a typed `<Service>Proxy` and
  `<Service>Skeleton` over the same C structs.
- Interop tests: C or C++ client against C or C++ server over every transport of the
  build (`runtime/tests/test_cpp.cpp`).
- `qmp_joint_control`: the demo's control loop in C++ (1 kHz `SetTarget`, `StateChanged`
  feedback, latency readout per second, reconnect). `scripts/target-demo.sh` runs it at
  priority 30.
- `bench/latency_cpp.cpp`: the 16-byte call through the C stubs and through the C++
  wrappers; `bench/run-latency.sh` and `bench/plot_latency.py` include it.

## [0.3.14] - 2026-11-29

Wire version 1 · reflection version 1

The low-severity findings of the independent review.

### Fixed
- `protoc-gen-qmp` rejects a method or topic whose message is larger than
  `QMP_MAX_PAYLOAD` (1 MiB). Such a schema compiled and then failed at run time.
- A server worker that gets an unexpected receive error pauses 10 ms before it retries
  instead of spinning at its current priority.
- QNX transport: `qmp_client_poll()` keeps one deadline for the whole call. A signal or an
  unrelated pulse restarted the full timeout before.

### Changed
- `qmp_server.h` states that `qmp_server_stop()` is final for a registration: to serve
  again, close the server and register it anew.

## [0.3.13] - 2026-11-29

Wire version 1 · reflection version 1

### Added
- `(qmp.allow_types)` is enforced. For a service that uses the option `protoc-gen-qmp`
  emits `<svc>_allow_types_resolve()` and `<svc>_allow_types_check()`; the second has the
  signature of the `acl_check` hook and refuses a restricted method with `EACCES` unless
  the caller's security-policy type is listed. `qmp_secpol_type_id()` looks type names up
  in the policy file (`$QMP_SECPOL_FILE`, else the system default).
- QNX transport: the caller's type id (`_msg_info.type_id`) is passed to the ACL hook in
  `qmp_cred_t.type_id`. It was always 0 before.
- `qmp_joint_server --enforce-types`; in `joint.proto` `SetTarget` is for `joint_ctrl_t`
  and `Stop` for `joint_ctrl_t` or `joint_safety_t`.
- The generator rejects an `allow_types` entry that is not a type name, and duplicates.

### Changed
- `libqmp` links `libsecpol` on QNX.

## [0.3.12] - 2026-11-29

Wire version 1 · reflection version 1

### Added
- `qmpctl uri <service> [method|topic]`: the uProtocol URIs of a service.
- `qmpctl stats <service>`: counters of a running server (calls, errors, ACL denials,
  control requests, samples published, subscribers, running and parked requests, uptime).
  Behind it: the control opcode `QMP_OP_STATS` (6), `qmp_stats_t` and
  `qmp_client_stats()`. A server with an older runtime answers `ENOSYS`; the wire version
  stays 1 because the opcode is an addition.
- `qmp_joint_client flood [SECONDS]`: a client that calls `GetState` back to back.
  `scripts/target-demo.sh` runs it at priority 8 next to the 500 Hz monitor, through the
  kill and the restart of the server.

## [0.3.11] - 2026-11-29

Wire version 1 · reflection version 1

### Added
- `bench/latency.c` with `bench/run-latency.sh` and `bench/plot_latency.py`: round-trip
  time of an echo call at 16 B, 1 KiB, 16 KiB and 64 KiB over both transports, throughput,
  CPU time per call, and the jitter of a 1 kHz caller under a CPU hog, under low-priority
  flood clients and under both. Timed with `ClockCycles()` on QNX. The CSV records the
  run conditions (image, compiler and flags, clock and throttling state, runmask,
  priorities).
- `bench/raw_flood_inversion.c`: the flood scenario with raw kernel calls.
- `docs/BENCHMARKS.md`: what is measured, how to run it and how to read it. Measured
  figures stay out of the repository until the licence check.
- `idl/examples/bench/echo/v1/echo.proto`: the echo service the benchmark uses.

### Fixed
- UDS transport: messages of 16 KiB and more failed with `EMSGSIZE` on QNX because the
  default socket buffers are smaller than one record. Both ends now ask for buffers that
  hold the largest message (V-QNX-049).

## [0.3.10] - 2026-11-29

Wire version 1 · reflection version 1

More fixes from the independent review.

### Fixed
- The `acl_check` hook now also guards topics: SUBSCRIBE and every PULL are checked with
  the topic id as the resource. Before, any client that could connect could read every
  topic, and PULL did not even need a subscription.
- `protoc-gen-qmp`: `<SVC>_MAX_MSG_SIZE` leaves room for the HELLO reply. For a service
  without topics whose largest message is under 16 bytes, a work buffer sized with
  `QMP_SERVER_WORKBUF_SIZE(<SVC>_MAX_MSG_SIZE, n)` made `qmp_server_register()` fail with
  `EMSGSIZE`.
- QNX transport: registering a name another server holds returns `EADDRINUSE`, as
  documented, instead of `EEXIST`.
- `qmpctl` refuses a reflection document that claims to be larger than 16 MiB.

### Changed
- The `on_cancel` and `on_client_gone` members of generated ops tables are documented as
  never called (they never were); the callbacks in `qmp_server_cfg_t` are the ones in use.
  The members will be removed in 0.4.0.
- `qmp_client.h` states that a `qmp_client_t` is not thread-safe.

## [0.3.9] - 2026-11-28

Wire version 1 · reflection version 1

Fixes from an independent review of the runtime.

### Fixed
- A deferred-reply slot was lost for good when `qmp_req_reply()` ran on another thread
  while the handler was returning `QMP_DEFERRED`. After as many such calls as the pool has
  slots, every deferred call failed with `EAGAIN`. The reply now frees the slot itself in
  that case.
- An unblock pulse that arrived between a handler returning `QMP_DEFERRED` and its request
  being parked was dropped, which left the client blocked until the application replied.
  Leaving the in-flight slot and parking are now one step.
- A request cancelled before its handler ran could be answered with `ECANCELED` twice, by
  the worker and by the pulse thread. The second answer could hit the same client's next
  request.
- QNX transport: a server no longer stops when another process sends it a pulse with the
  internal stop code. The pulse only takes effect after `qmp_server_stop()` was called in
  the server's own process.
- QNX transport: `qmp_client_poll()` reported the server as gone whenever any connection of
  the process died. It now reacts only to its own server's connection, and a fresh
  connection discards pulses left over from the previous session.
- README: the round-trip latency figures are removed until the licence terms for publishing
  benchmarks are checked.
- DESIGN, DECISIONS, RISKS, SCAFFOLD and VERIFY no longer describe functions and behaviour
  that do not exist.

## [0.3.8] - 2026-11-28

Wire version 1 · reflection version 1

### Fixed
- `scripts/target-secpol-check.sh` works on the quick-start image: it passes the policy
  file to `on -S`, because the image has no `/proc/boot/secpol.bin` to resolve type names
  from, and the test policy grants the server type its service name and gives the unlisted
  type a rule of its own so that it is a valid type. The script now says that the board
  must be rebooted afterwards.

## [0.3.7] - 2026-11-28

Wire version 1 · reflection version 1

### Fixed
- Data race in `qmp_joint_server`: the `Stop` handler wrote the stopped flag on one worker
  while `GetState` read it on another, and the publisher shared the sequence number with
  `SetTarget`. The demo state is now guarded by a mutex. The race made the TSan job of the
  host workflow fail intermittently since 0.3.1.
- `qmp_bench_prio_inversion` waits until the server and hog threads have set their
  priority before it checks the result and starts measuring; its stop flags are atomic.

## [0.3.6] - 2026-11-28

Wire version 1 · reflection version 1

### Fixed
- Building from a fresh clone for QNX without an activated virtualenv failed in the middle
  of the build with `No module named 'google'`. CMake now also looks for `protoc-gen-qmp`
  in the checkout's `.venv` or `venv`, and otherwise stops at configure time with the
  command that installs it. The README states the step.
- `clang-tidy` 21 and `cppcheck` 2.19 report nothing on the tree any more; the CI
  `cppcheck` step named a file that no longer exists.
- README: the expected `ctest` total is 133.

## [0.3.5] - 2026-11-28

Wire version 1 · reflection version 1

### Added
- `qmp_qnx_probe` checks eleven more `docs/VERIFY.md` entries: the messages a server sees
  during `name_open`, truncation of an oversized message, the 64-bit rcvid in the unblock
  pulse, a normal reply after an unblock request, `TimerTimeout` timing, `MsgPause`, and
  anonymous, sealed, revocable shared memory handed to another process by handle.
- `bench/run.sh` records the run conditions before and after the runs (ARM clock,
  temperature and throttling flags from `vcgencmd`) in `conditions.txt`.
- `scripts/target-secpol-check.sh` and `tools/probe/secpol/joint.secpol`: an opt-in check
  that a security policy keeps an unlisted process type away from a service. It loads a
  policy into the target's kernel and is therefore not part of the smoke run.

## [0.3.4] - 2026-11-28

Wire version 1 · reflection version 1

### Added
- `qmp_qnx_probe` (`tools/probe/`, QNX builds only): checks the kernel facts the native
  transport relies on directly against the QNX API, one line per `docs/VERIFY.md` entry —
  message and IOV lengths, client credentials, cross-thread replies, registered and
  updateable events, pulse priorities, priority behaviour with queued senders, unblock
  requests, client and server death, `name_attach` on a caller-created channel and
  `ClockCycles`.

### Fixed
- `-DQMP_SANITIZER=ubsan` links on QNX: the UBSan runtime is linked by name, because
  `qcc`/`q++` do not add it.

## [0.3.3] - 2026-11-27

Wire version 1 · reflection version 1

### Added
- `qmp_joint_client monitor [state|log] [SECONDS] [MIN_HZ]`: a live readout with one line
  per second (update rate, updates dropped, longest gap) that reconnects and resubscribes
  when the server dies.
- `scripts/target-demo.sh`: the joint demo on the target — a 500 Hz `StateChanged` stream,
  `kill -9` of the server after 4 s, restart after 6 s — with pass/fail checks.

### Fixed
- `qmp_joint_server --publish-ms N` paces the publisher with absolute deadlines. The
  relative sleep it used was rounded up by the timer tick, so `--publish-ms 2` delivered
  about 333 Hz on the RPi5 instead of 500 Hz.

## [0.3.2] - 2026-11-27

Wire version 1 · reflection version 1

### Added
- Priority-inversion benchmark `qmp_bench_prio_inversion` (`bench/prio_inversion.c`,
  `-DQMP_BUILD_BENCH=ON`, on in every preset): a priority-30 caller, a priority-10 server
  and a priority-15 CPU hog on one core, over native message passing, native message
  passing without inheritance (`--fixed-priority`) and UDS. It reports the latency
  distribution and the priority the handler ran at, and can dump every sample.
- `bench/run.sh` runs the six configurations on the target pinned to one CPU and collects
  the results; `bench/plot.py` turns them into a Markdown table and an SVG chart.

## [0.3.1] - 2026-11-27

Wire version 1 · reflection version 1

### Added
- `protoc-gen-qmp` generates one-way methods end to end: a client stub
  `<svc>_<Method>(c[, req])` with an `_ex` form taking call options, and a server trampoline
  that calls `ops-><Method>(ctx, info[, in])` after the receipt reply. Until now the
  descriptor carried a NULL handler and the call failed with `ENOSYS`.
- Joint demo: the server implements `Stop` (mode `stopped` until the next `SetTarget`) and
  `qmp_joint_client stop` sends it.
- `scripts/target-smoke.sh`: scenario `joint 6b` checks on the target that the one-way
  handler runs at the worker's base priority after the caller was released (V-QNX-011),
  and the `qmpctl` call scenario sends `Stop`.

### Fixed
- A one-way handler now runs at the worker's own priority. On QNX 8 a receiving thread
  keeps the sender's priority after the reply until its next receive (measured on the
  RPi5, V-QNX-011), so the runtime restores the worker's priority after the receipt reply.

### Changed
- The ops-table member of a one-way method that has a request payload now receives it:
  `int (*M)(void *ctx, const qmp_req_info_t *info, const <Request> *in)`. No such handler
  could be called before this release.

## [0.3.0] - 2026-11-27

Wire version 1 · reflection version 1

### Added
- Topics with notify-then-pull delivery over registered events: `LATEST` and `QUEUE` modes,
  loss accounting, resubscription after a server restart (ADR-003).
- UDS transport over `AF_UNIX`/`SOCK_SEQPACKET` for benchmarks and host tests, also built on
  QNX. It has no priority inheritance (ADR-004).
- `qmpctl` with `list`, `describe`, `call` and `subscribe`, driven only by reflection data
  that every generated service serves through the new `QMP_OP_REFLECT` control opcode
  (ADR-010).
- Semantic versioning (ADR-011): `include/qmp/qmp_version.h` as the single source of the
  version, `QMP_VERSION_STRING`, `QMP_VERSION_HEX`, `QMP_VERSION_AT_LEAST()` and
  `QMP_WIRE_VERSION`; `qmp_version_string()`, `qmp_version_number()`, `qmp_wire_version()`,
  `qmp_wire_version_compatible()`, `qmp_build_id()` and `qmp_build_version()`.
- HELLO advertises the wire version in both directions and the server's runtime version in
  the reply, in bytes that were zeroed padding before. `qmp_client_server_wire_version()`
  and `qmp_client_server_runtime_version()` read them. A peer that sends 0 is a pre-0.3.0
  build and is treated as wire version 1, so this stays compatible with 0.2.0.
- `qmpctl --version` reports the wire and reflection versions and has a `--json` form;
  `qmpctl describe` shows the runtime, wire version and generator of the remote service.
- Generated headers refuse to compile against a runtime of another minor version.
- `scripts/check-version.sh` and a tag-triggered release workflow.

### Changed
- `protoc-gen-qmp` takes its version from the product version instead of its own number.
- `qmp_hello_t._pad0[2]` is now `wire_version` and `_pad0`; `qmp_hello_reply_t._pad0[2]` is
  `wire_version` and `_pad0`, and `_pad1` is `runtime_version`. Sizes and offsets of all
  other fields are unchanged.

## [0.2.0] - 2026-11-16

Wire version 1

### Added
- Native QNX message-passing transport: `name_attach`, `MsgSendv`, unblock and disconnect
  pulses, with the receiving thread inheriting the caller's priority (ADR-009).
- Deferred replies from a fixed pool, one-way calls, client timeouts with in-flight
  cancellation, and client and server death handling with reconnect.
- `acl_check` hook on kernel-provided client credentials.
- Two-process target scenarios in `scripts/target-smoke.sh`, run on the Raspberry Pi 5
  (ADR-008).

## [0.1.0] - 2026-11-09

Wire version 1

### Added
- `protoc-gen-qmp` for synchronous methods: validated schema to C11 fixed layouts with
  static asserts, ids, UUri constants, client stubs and the server ops table (ADR-001,
  ADR-002).
- C11 runtime core with a stable C ABI and caller-provided storage: header codec, UCode
  mapping, dispatch and the HELLO version handshake (ADR-006).
- In-process fake transport for host tests.

0.1.0 and 0.2.0 were not tagged: their sources all report 0.1.0. The entries describe the
state of `main` after the W1 and W2 merges (commits `8fdc41116eb0` and `d924da1f1be8`).

[Unreleased]: https://github.com/miketsukerman/qmp/compare/v0.3.0...HEAD
[0.3.0]: https://github.com/miketsukerman/qmp/releases/tag/v0.3.0
