# qmp design

Service-oriented communication over QNX native message passing, with uProtocol-compatible
service definitions. Status: **implemented through W3 (0.3.x)**. The document started as the
pre-implementation draft of 2026-11-09; parts that are still only designed (C++ wrappers,
uProtocol adapter, shared-memory path, secpol generation) are marked "not implemented".

Decisions referenced as ADR-nnn live in [DECISIONS.md](DECISIONS.md). Unverified platform
assumptions are tagged `VERIFY(qnx8)` / `VERIFY(up)` and tracked in [VERIFY.md](VERIFY.md).

Design answers fixed on 2026-11-09 (Q1–Q6):

| # | Question | Decision |
|---|----------|----------|
| Q1 | Wire framing | Two-IOV send (header IOV + user POD struct IOV); server receives into one preallocated buffer |
| Q2 | Call timeouts | Hard per-call timeout via `TimerTimeout(_NTO_TIMEOUT_SEND\|_NTO_TIMEOUT_REPLY)`; server sees `_PULSE_CODE_UNBLOCK` |
| Q3 | Client callback thread | No hidden threads. `qmp_client_poll()` on the application's thread |
| Q4 | HELLO | Implicit inside `qmp_client_connect()`; `server_generation` cached in the client |
| Q5 | up-spec pin | Latest **stable** tag `v1.5.8` (commit `cab8338`); see ADR-005 |
| Q6 | Server threading | N identical workers (default 4) RECEIVE-blocked on one channel; deferred requests in a fixed caller-provided pool |

---

## 1. Components

```
 HOST (Ubuntu)                                   TARGET (QNX 8.0, RPi5 primary / RPi4 secondary / x86_64)
 ─────────────────────────────                    ──────────────────────────────────────────────────────────
 joint.proto ─┐                                   ┌─ Process A: joint_service (C) ───────────────────────┐
 uoptions.proto├─► protoc ─► protoc-gen-qmp ──┐   │  user code: handlers, publish loop                   │
 qmp/options.proto┘  (python, Jinja2)         │   │  ───────────────────────────────────────────────────  │
                                              │   │  joint.qmp.h / joint.qmp.c  (generated C11 bindings)  │
          generated artefacts:                │   │  ───────────────────────────────────────────────────  │
          joint.qmp.h  joint.qmp.c            ├──►│  libqmp core (C11): hdr codec, dispatch, subs, deferred│
          joint.qmp.hpp (optional)            │   │  libqmp transport/qnx: ChannelCreate, MsgReceivev,     │
          joint.reflect.json                  │   │     MsgReplyv, MsgError, MsgDeliverEvent, shm handles  │
          joint.secpol.txt (optional)         │   └──────────────────────┬────────────────────────────────┘
                                              │                          │ MsgReceive / MsgReply / MsgDeliverEvent
                                              │   ┌──────────────────────▼────────────────────────────────┐
                                              │   │  QNX Neutrino microkernel  (procnto)                   │
                                              │   │  channels · connections · pulses · priority inheritance│
                                              │   │  registered events · shm handles · secpol              │
                                              │   └───▲──────────────▲────────────────▲───────────────────┘
                                              │       │ MsgSend      │ MsgSend        │ MsgSend
                                              │   ┌───┴───────────┐ ┌┴──────────────┐ ┌┴─────────────────────┐
                                              └──►│ Process B:    │ │ Process C:    │ │ Process D:           │
                                                  │ control (C++) │ │ qmpctl (C++)  │ │ uP app via adapter   │
                                                  │ joint.qmp.hpp │ │ reflect.json  │ │ up-cpp UTransport    │
                                                  │ joint.qmp.h   │ │ qmp C ABI     │ │ qmp uP adapter (C++) │
                                                  │ libqmp        │ │ libqmp        │ │ libqmp C ABI         │
                                                  └───────────────┘ └───────────────┘ └──────────────────────┘

 HOST-ONLY test/bench path (no kernel message passing):
   libqmp core + transport/uds (AF_UNIX SOCK_SEQPACKET) — same C API, benchmarks and CI only (ADR-004)
   libqmp core + transport/fake (in-process queues) — unit tests
```

Layering inside one process, top to bottom. Each layer only calls the one below it.

| Layer | Language | Depends on | Notes |
|-------|----------|-----------|-------|
| user code | C or C++ | generated bindings | handlers run on libqmp worker threads at inherited priority |
| `joint.qmp.hpp` | C++17 header-only | `joint.qmp.h`, `include/qmp/cpp/qmp.hpp` | wraps the **same** structs; no copies |
| `joint.qmp.h/.c` | C11 | `include/qmp/*.h` | ids, POD structs, stubs, dispatch table, reflection blob |
| libqmp core | C11 | libc only | header codec, dispatch, subscription registry, deferred pool, versioning, errors |
| libqmp transport | C11 | QNX libc (`<sys/neutrino.h>`, `<sys/dispatch.h>`) | one of: qnx, uds (bench/host tests only, **no priority inheritance**, ADR-004), fake (tests) |

---

## 2. Wire protocol v1

Native byte order, 8-byte alignment, single node (no Qnet in 8.0). Header first, then payload.

"v1" is `QMP_WIRE_VERSION` in `<qmp/qmp_version.h>`. It is separate from the product version
and changes only when two builds could no longer talk (ADR-011).

```c
#define QMP_MSG_TYPE   ((uint16_t)(_IO_MAX + 0x100))   /* 0x2FF; > _IO_MAX as required */

enum qmp_flags {
    QMP_F_ONEWAY       = 1u << 0,  /* server replies before running the handler        */
    QMP_F_IS_REPLY     = 1u << 1,  /* set by server in every MsgReply header            */
    QMP_F_SHM_ATTACHED = 1u << 2,  /* payload is followed by qmp_shm_desc_t (stretch)   */
    QMP_F_APP_ERROR    = 1u << 3,  /* status != OK; payload may be absent               */
    QMP_F_CONTROL      = 1u << 4,  /* resource_id is a qmp control opcode, not a method */
};

typedef struct qmp_hdr {            /* 24 bytes */
    uint16_t type;                  /* 0  QMP_MSG_TYPE                                  */
    uint16_t flags;                 /* 2  qmp_flags                                     */
    uint16_t service_id;            /* 4  uProtocol service id                          */
    uint16_t instance_id;           /* 6  0x0000 = default instance (uProtocol)         */
    uint16_t resource_id;           /* 8  method <0x8000 | topic >=0x8000 | control op  */
    uint8_t  ver_major;             /* 10                                               */
    uint8_t  ver_minor;             /* 11                                               */
    uint32_t payload_len;           /* 12 bytes following the header                    */
    int32_t  status;                /* 16 replies: UCode, 0 = OK                        */
    uint8_t  up_priority;           /* 20 UPriority 1..7 from adapter; 0 = native call  */
    uint8_t  reserved[3];           /* 21 sender zeroes, receiver ignores               */
} qmp_hdr_t;
_Static_assert(sizeof(qmp_hdr_t) == 24, "");
_Static_assert(offsetof(qmp_hdr_t, payload_len) == 12, "");
_Static_assert(offsetof(qmp_hdr_t, status) == 16, "");
_Static_assert(offsetof(qmp_hdr_t, up_priority) == 20, "");
```

Control opcodes (`QMP_F_CONTROL` set; `resource_id` field):

| op | value | request payload | reply payload |
|----|-------|-----------------|---------------|
| `QMP_OP_HELLO` | 1 | `qmp_hello_t {u16 service_id; u16 instance_id; u8 ver_major; u8 ver_minor; u8 wire_version; u8 pad;}` — `wire_version` is the client's `QMP_WIRE_VERSION`; 0 means a pre-0.3.0 peer and is read as 1 (ADR-011) | `qmp_hello_reply_t {u8 ver_major; u8 ver_minor; u8 wire_version; u8 pad; u32 server_generation; u32 max_msg_size; u32 runtime_version;}` — `runtime_version` is the server's `QMP_VERSION_HEX`, 0 = unknown — or `MsgError(ENOTSUP)` on a service-major or wire-version mismatch |
| `QMP_OP_SUBSCRIBE` | 2 | `qmp_subscribe_t {u16 topic_id; u16 event_len; u8 pad[4]; u8 event[64];}` — `event` is the client's **registered** `struct sigevent`, rewritten in place by `MsgRegisterEvent` (V-QNX-042); opaque to the core | `qmp_subscribe_reply_t {u32 sub_id; u16 mode; u16 depth; u64 seq;}` — `seq` is the newest published sequence (0 = none yet); only *newer* updates are delivered |
| `QMP_OP_UNSUBSCRIBE` | 3 | `qmp_unsubscribe_t {u32 sub_id; u8 pad[4];}` | empty |
| `QMP_OP_PULL` | 4 | `qmp_pull_t {u16 topic_id; u8 pad[6]; u64 after_seq;}` — `after_seq` is the newest sequence the client has consumed; the source of truth (pulses are advisory, V-QNX-044) | `qmp_pull_reply_t {u64 seq; u64 dropped; u32 remaining; u32 count;}` + `count` (0 or 1 in v1) sample structs; `dropped` counts overwritten/overflowed updates, never hidden; `remaining > 0` ⇒ pull again |
| `QMP_OP_REFLECT` | 5 | `qmp_reflect_t {u32 offset; u32 max_len;}` — a window of the service's reflection JSON (§3.9) | `qmp_reflect_reply_t {u32 total_len; u32 len;}` + `len` bytes (at most `QMP_REFLECT_CHUNK_MAX` = 4096, not NUL-terminated); `len == 0` at or past the end — or `MsgError(ENOSYS)` when the service carries no reflection data |
| `QMP_OP_STATS` | 6 | empty | `qmp_stats_t` (72 bytes, §3.9), or `MsgError(ENOSYS)` from a runtime older than 0.3.12 |

Payload rules (generator-enforced):

* Payload structs are POD, field-number order, explicit `_padN` members, 8-byte total size
  multiple, `_Static_assert` on `sizeof` and every `offsetof`.
* `string`/`bytes` → `struct { uint16_t len; char data[N]; }` (N = `qmp.max_len`; no NUL
  requirement; receiver validates `len <= N`).
* `repeated T` → `struct { uint32_t count; uint32_t _pad; T items[N]; }` (N = `qmp.max_count`;
  receiver validates `count <= N`).
* Zero-field messages (`Empty`) are special: `payload_len = 0`, the generated functions omit the
  parameter. No zero-sized C struct is ever emitted.
* Sender zeroes padding; receiver ignores it. All received data is untrusted and bounds-checked
  before the handler sees it.

Validation order on the server, per `runtime-c.instructions.md`: pulses → `_IO_CONNECT` →
other `_IO_*` → qmp header (type, size ≥ header, `payload_len` == received − 24, known
service/instance/resource, major version, flags) → payload bounds → dispatch.

---

## 3. Sequence diagrams

Notation: `──►` MsgSend/MsgSendv (blocking), `◄──` MsgReply/MsgError, `~~►` pulse/event.
`K` is the kernel.

### 3.1 Connect + HELLO (implicit, Q4)

```
 client (prio 20)                    K                          server workers (base prio 10)
 ───────────────                    ───                         ──────────────────────────────
 name_open("qmp/0101-0000/v1") ────►│                            name_attach done at init
                                    │  (procnto name resolution; _IO_CONNECT handling: VERIFY V-QNX-003)
 ◄────────────── coid               │
 MsgSendv(coid, [hdr CONTROL/HELLO, qmp_hello_t]) ──►  worker T1 unblocks @ prio 20 (inherited)
                                    │                            validate hdr, major == 1 ? ver_minor stored
 ◄──── [hdr IS_REPLY, qmp_hello_reply_t{1,0,gen=7,max=4096}] ── MsgReplyv
 cache: server_generation=7, server_minor=0                     T1 back to prio 10, MsgReceivev
 return EOK from qmp_client_connect()
```

Major mismatch: server `MsgError(rcvid, ENOTSUP)`; client returns `ENOTSUP`, no retry.
The client's private notification channel (`_NTO_CHF_COID_DISCONNECT`) is created by the first
`qmp_client_subscribe()`. A client without subscriptions has no such channel and learns that
its server died from the next call, which fails with `ESRCH`.

### 3.2 Sync method call

```
 client (prio 20)                           K             worker T2 (base 10)
 Joint_SetTarget(c,&req,&rep,&status)
   TimerTimeout(MONO, SEND|REPLY, ns=50ms)
   MsgSendv(coid, iov[hdr][req]=2, iov[hdr][rep]=2) ──►  T2 runs @20 ; MsgReceivev into rxbuf[max_msg]
                                                          validate hdr+payload
                                                          ops->SetTarget(ctx, req, in, out, &st) → QMP_HANDLED
 ◄──── MsgReplyv(rcvid, 0, [hdr IS_REPLY status=st][out]) ─
 returns EOK, *status = st                                T2 back to 10, MsgReceivev
```

The message itself costs two kernel calls per round trip (MsgSendv / MsgReplyv), plus
`TimerTimeout` when a timeout is armed. Around the handler the server also calls `MsgInfo`
once (the unblock check of §3.3) and takes two short internal mutexes. No heap, no copies
beyond the kernel's.

### 3.3 Deferred reply with client timeout (Q2, Q6)

```
 client (prio 20)                     K                 worker T1          worker T3           user thread
 MsgSendv(GetState) ────────────────►│ T1 @20: handler returns QMP_DEFERRED
                                     │        req slot taken from deferred pool, rcvid kept
                                     │ T1 → MsgReceivev (prio back to 10)                    ... slow work ...
 [50 ms elapse]                      │
 kernel: client timeout, but channel has _NTO_CHF_UNBLOCK
 ◄── client stays REPLY-blocked ──── │ ~~► _PULSE_CODE_UNBLOCK{rcvid} to T3
                                     │ T3: find deferred req by rcvid
                                     │     ops->on_cancel(ctx, req)     (user drops its pointer)
                                     │     MsgError(rcvid, ECANCELED)   (releases client)
 MsgSendv returns -1, errno ECANCELED│ VERIFY V-QNX-006: errno seen by client
 client: own deadline expired        │
 → maps ECANCELED to ETIMEDOUT       │
 Joint_GetState returns ETIMEDOUT    │
                                     │                                   Joint_GetState_reply(req,...)
                                     │                                   → EINVAL (slot already released);
                                     │                                     tolerated, never asserts
```

Rules: the `qmp_req_t*` stays valid until replied, cancelled, or client disconnect. The deferred
pool is caller-provided (`qmp_req_t slots[8]`); when full the server replies `MsgError(EAGAIN)`
(UCode `RESOURCE_EXHAUSTED` reported by client). There is no generation counter in `qmp_req_t`:
once a request was replied or `on_cancel` returned, its pointer is dead, and using it after the
slot was handed to a newer request is undefined, like a double free. The application drops
the pointer in `on_cancel`.

**Timeout and cancellation contract** (applies to parked *and* running requests):

* The server cannot tell a client timeout from a signal: both arrive as the same
  `_PULSE_CODE_UNBLOCK`. It therefore always replies the neutral `MsgError(rcvid, ECANCELED)`.
  The client maps `ECANCELED` to `ETIMEDOUT` only when its **own** `CLOCK_MONOTONIC` deadline
  has passed; a signal-caused unblock surfaces as `ECANCELED`.
* Before cancelling anything, the server confirms with `MsgInfo()` that
  `_NTO_MI_UNBLOCK_REQ` is still set (V-QNX-037), so a stale pulse (the rcvid was already
  replied and possibly reused) is dropped instead of cancelling a newer request.
* A **running** synchronous handler is never interrupted. Each worker owns a preallocated
  in-flight slot `{rcvid, scoid, state}`; the unblock path marks it `CANCELED` and releases
  the client immediately, while the handler keeps running and can only observe this by
  polling `qmp_req_canceled(req)` at a rate of its choosing. When the handler returns, the
  worker rechecks the slot under the pool mutex: if cancelled, the result is **discarded**
  and no second reply is sent (single-reply invariant: whoever first claims the slot —
  canceller or owning worker — is the only one that replies to that rcvid).
* Consequence for callers: **a timed-out call may still have executed, partially or fully.**
  `ETIMEDOUT`/`ECANCELED` mean "no result was delivered", not "nothing happened". Methods
  with side effects must be idempotent or the application must reconcile after a timeout.
* The worker's priority is *not* dropped when its request is cancelled. The kernel boost
  lasts only until the cancel reply/`MsgError`; after that the thread finishes the handler at
  the priority it already has and resets at the next `MsgReceive`. An explicit
  `pthread_setschedparam` from the cancelling thread would race with the handler and is not
  worth the complexity for a window bounded by the handler's own `qmp_req_canceled` poll
  rate.
* Pulses are served even when every worker is busy: a dedicated pulse thread blocks in
  `MsgReceivePulse()` on the same channel and only consumes pulses, never messages
  (V-QNX-038). Workers that are RECEIVE-blocked may also pick up pulses; both paths call the
  same idempotent handlers.
* A client disconnect (`_PULSE_CODE_DISCONNECT`) cancels that process's parked requests
  (`on_cancel`, no reply — the rcvid is dead) and marks its running in-flight requests
  `CANCELED` so their late results are discarded.

### 3.4 One-way call

```
 client (prio 30)                           worker T1
 MsgSendv([hdr ONEWAY, Stop payload_len=0]) ──►  T1 @30: validate, MsgReplyv(rcvid, 0, [hdr IS_REPLY]) immediately
 ◄──── returns EOK (handler has NOT run yet)      runtime restores T1's own priority (10)
                                                  ops->Stop(ctx, &info)  runs at T1's base priority
```

The kernel does not lower T1 by itself: on QNX 8 a receiving thread keeps the sender's
priority after the reply until its next receive (V-QNX-011, measured on the RPi5). libqmp
therefore records each worker's priority before its first receive and sets it back after the
receipt reply of a one-way request.

Reply-before-work keeps the caller unblocked for the minimum time; the trade-off (handler runs at
server base priority, not caller priority) is documented in the handler callback docs.
`MsgSendPulse` is used only for payload-free internal signals, never for user methods.

### 3.5 Subscribe + MsgDeliverEvent + pull (notify-then-pull, ADR-003)

```
 client (prio 20)                                      K              server
 init: chid_c = ChannelCreate(_NTO_CHF_COID_DISCONNECT|_NTO_CHF_UNBLOCK)
       self_coid = ConnectAttach(0,0,chid_c,...)
 subscribe_StateChanged(c,&sub,cb,ctx):
   SIGEV_PULSE_INIT(&ev, self_coid, SIGEV_PULSE_PRIO_INHERIT, QMP_PULSE_TOPIC, 0)
   SIGEV_MAKE_UPDATEABLE(&ev)                                       VERIFY V-QNX-045
   MsgRegisterEvent(&ev, coid_server)   /* rewrites ev in place */  VERIFY V-QNX-042
   MsgSendv([hdr CONTROL/SUBSCRIBE, {topic 0x8001, event blob = ev}]) ► register (scoid,rcvid,topic,ev)
 ◄──────────────────────────────── [{sub_id=3, mode=LATEST, depth=1, seq=41}]

 ... later, server publish_StateChanged(&sample):
                                                                     lock: copy sample into slot, seq=42,
                                                                     snapshot subscribers; unlock
                                                                     for each subscriber: MsgDeliverEvent(rcvid, &ev)
                                                                       with pulse value = seq   (no lock held)
 ◄~~~ pulse on chid_c  {code QMP_PULSE_TOPIC, value seq=42} ────────── (ESRCH/EACCES/EBADF → drop subscriber;
                                                                        EAGAIN = pulse lost, fine: V-QNX-044)
 qmp_client_poll(c, timeout):
   MsgReceivePulse(chid_c)             /* value is advisory only */
   for every active sub:               /* drain; the cursor is the source of truth */
     MsgSendv([hdr CONTROL/PULL,{topic 0x8001, after 41}]) ─────────► reply [{seq 42, dropped 0, remaining 0, count 1}][JointState]
     cb(ctx, &sample, len, 42, dropped) on the polling thread; repeat while remaining > 0
```

Pulse coalescing is a feature: in LATEST mode the client only ever pulls the newest sample
and `dropped` counts the overwritten ones. In QUEUE{depth} mode the server keeps a ring per
topic; `remaining` tells the client to pull again and overflow surfaces as `dropped`. The
server **never** MsgSends to a client (deadlock-free by construction).

Deltas vs the original sketch (implemented in W3): SUBSCRIBE carries the whole registered
`sigevent` as an opaque ≤64-byte blob, not an int32 handle — `MsgRegisterEvent` rewrites the
struct and the server must pass it back verbatim (V-QNX-042). PULL is keyed by `topic_id` +
`after_seq` (not `sub_id`) and returns at most one sample, plus an explicit 64-bit `dropped`
count. The topic storage lives in a caller-provided `cfg.topicbuf`
(`QMP_TOPIC_STATE_SIZE`/`QMP_SUBTABLE_SIZE`, no heap); `topicbuf == NULL` disables topics
(register succeeds, SUBSCRIBE/publish fail `ENOTSUP`). After a server restart, subscription
ids and event registrations die with the connection; `qmp_client_reconnect` re-registers and
re-subscribes automatically (V-QNX-046).

### 3.6 Client crash

```
 client B (crashes)             K                               server worker
   process exits               │ all coids of B closed
                               │ ~~► _PULSE_CODE_DISCONNECT{scoid} once per client process
                               │                                 for subs where sub.scoid==scoid: remove
                               │                                 for deferred req where req.scoid==scoid:
                               │                                     cfg.on_cancel(ctx, req); release slot
                               │                                 ConnectDetach(scoid)  (last: only now may
                               │                                     the kernel reuse the scoid, 0.4.0)
                               │                                 shm handles of pid: shm_revoke (stretch)
```

Deferred `MsgReply` to a dead client fails with `ESRCH`/`EBADF`; the runtime treats this as success.

### 3.7 Server crash + client reconnect

```
 client (poll loop)                            K                       server (restarts, generation 8)
                                               │ server dies → all its channels destroyed
 ◄~~~ _PULSE_CODE_COIDDEATH{coid} on chid_c ─── │ (channel created with _NTO_CHF_COID_DISCONNECT)
 qmp_client_poll: marks the client disconnected, returns ESRCH
 any in-flight MsgSendv returns ESRCH/EBADF → generated call returns ESRCH (UCode UNAVAILABLE)
 application calls qmp_client_reconnect(): backoff 10ms,20ms,...,max 1s (configurable):
   name_open fails ENOENT → retry                                      name_attach("qmp/0101-0000/v1")
   name_open ok → HELLO → reply {gen=8}  ──────────────────────────────►
   qmp_client_server_generation() now returns 8 (it was 7): the server restarted
   for each sub: MsgRegisterEvent again (new coid), SUBSCRIBE again
   each cursor starts at the new server's current sequence: only later updates are delivered
```

Reconnect is an explicit call, `qmp_client_reconnect()`, on the application's thread — never
inside `qmp_client_poll()` and never on a hidden thread (Q3). There is no state callback: the
application sees `ESRCH` and compares `qmp_client_server_generation()` before and after.

### 3.8 uProtocol REQUEST/RESPONSE through the adapter (stretch, ADR-005)

```
 uP client app (up-cpp)        qmp uTransport adapter (proc D)            K      joint_service (C)
 UMessage{REQUEST, src=//D/…, sink=/0101/1/1, prio=CS4, ttl=50ms, payload=SetTargetRequest(protobuf)}
   transport.send(msg) ──────►  decode payload with protobuf → demo_joint_v1_SetTargetRequest (POD)
                                map sink UUri: ue_id 0x00000101 → svc 0x0101 inst 0; res 1 → method 1
                                map CS4 → QNX prio 16 (table §5.4): pthread_setschedprio(self,16)
                                hdr.up_priority = 5 (UPRIORITY_CS4), timeout = ttl
                                qmp_call(c, 1, &req, &rep, ttl) ──────────►  worker @16, handler, reply
                                ◄───────────────────────────────────────────
                                build UMessage{RESPONSE, reqid=msg.id, commstatus=UCode(status)}
                                encode rep → protobuf bytes
   listener.onReceive(resp) ◄───
```

The adapter is the only place protobuf *encoding* exists; the native path never serialises.
PUBLISH maps to a qmp subscription driven by the adapter's own `qmp_client_poll()` thread.

### 3.9 Reflection and `qmpctl` (ADR-010)

Every generated service embeds its `<svc>.reflect.json` and points its `qmp_service_desc_t` at
it; the runtime serves the bytes through `QMP_OP_REFLECT`. A tool therefore needs nothing but
the C ABI and a running service — no generated code, no side file, no registry.

```
 qmpctl (proc C)                                   K            joint_service (C)
 opendir("/dev/name/local/qmp") → "0101-0000/v1"                (the names ARE the registry)
 qmp_client_connect(0x0101, 0, major 1, minor 0)   ── HELLO ──►
 qmp_client_reflect(offset 0, cap 4096)  MsgSendv([hdr CONTROL/REFLECT, {0, 4096}]) ──────►
      ◄────────────── MsgReplyv([hdr][{total 5866, len 4096}][blob + 0 … 4096))
 qmp_client_reflect(offset 4096, …)      … until offset == total_len
 parse + validate the document (every offset/size bounds-checked: it is untrusted input)
 `call`:      JSON ──encode by reflection──► POD payload ── qmp_client_call ──► handler
              reply POD ──decode──► JSON on stdout
 `subscribe`: qmp_client_subscribe + qmp_client_poll; one JSON line per pulled sample
```

* The chunk is replied **straight from the constant blob** (a third reply iov part): it never
  passes through the per-worker work buffer, so its size is independent of the interface's
  `max_msg_size` and no memory is reserved for it.
* REFLECT is a control opcode like HELLO: it is not subject to the per-method `acl_check`
  hook. It discloses the interface (names, ids, layouts), never data. SUBSCRIBE and PULL
  carry topic data and do go through the hook, with the topic id as the resource. Channel-level access
  is still governed by secpol `channel connect` rules.
* `QMP_OP_STATS` (6, since 0.3.12) is the other tool opcode: an empty request, answered with
  `qmp_stats_t` (72 bytes: uptime, calls, errors, ACL denials, control requests, samples
  published, and the current subscribers, running handlers and parked requests). The
  counters are relaxed atomics incremented on the call path and read one by one, so a
  reply is not a consistent snapshot. Like REFLECT it bypasses `acl_check` and discloses
  no payload data. A later runtime may append fields; clients read the prefix they know.
* Tools only — it allocates nothing and takes no lock, but a control loop has no reason to
  call it.
* A hand-written descriptor (`reflect_json == NULL`) and a runtime older than the opcode both
  answer `ENOSYS`; `qmpctl --reflect <svc>.reflect.json` covers those services.
* `qmpctl list` enumerates names (`/dev/name/local/qmp/<svc>-<inst>/v<major>` on QNX,
  V-QNX-048; `$QMP_UDS_DIR/qmp.<svc>-<inst>.v<major>.sock` on the uds transport) and asks each
  service who it is. A name nobody answers behind is shown as stale, not hidden.
* JSON mapping: bool → `true`/`false`; integers → numbers (decimal/hex strings accepted on
  input); float/double → numbers (`"NaN"`, `"Infinity"`, `"-Infinity"`); enum → value name
  (number accepted; printed when unnamed); string → string; bytes → base64; nested message →
  object; repeated → array. Encoding is strict (unknown key, wrong type, value out of range,
  `max_len`/`max_count` exceeded are errors, never truncation); absent keys keep the proto3
  default.
* `qmpctl` connects with minor version 0 and the priority it was started with: the call is a
  normal `MsgSend`, so `on -p <prio> qmpctl call …` exercises priority inheritance like any
  other client.

---

## 4. Generated API sketches — `demo.joint.v1.Joint`

### 4.1 C header `joint.qmp.h` (excerpt)

This is the original sketch. The generated header is the reference
(`codegen/tests/golden/joint/joint.qmp.h`); it differs in these points: there is no
`qmp_client_run()` and unsubscribing is `<svc>_unsubscribe_<Topic>()`; topic callbacks also
receive a `dropped` count and subscriptions use a generated `<Topic>_sub_t`; `register` takes
the instance id; `on_cancel` and `on_client_gone` are set in `qmp_server_cfg_t`, not in the ops
table (ADR-009); deferred replies go through `qmp_req_reply()`.

```c
/* SPDX-License-Identifier: Apache-2.0 */
/* Generated by protoc-gen-qmp 0.1 from joint.proto — DO NOT EDIT */
#ifndef DEMO_JOINT_V1_JOINT_QMP_H
#define DEMO_JOINT_V1_JOINT_QMP_H
#include <qmp/qmp.h>
#include <qmp/qmp_client.h>
#include <qmp/qmp_server.h>
#ifdef __cplusplus
extern "C" {
#endif

/* ---- ids (from uprotocol.* options) ------------------------------------- */
#define DEMO_JOINT_V1_JOINT_SERVICE_ID      0x0101u
#define DEMO_JOINT_V1_JOINT_SERVICE_NAME    "demo.joint.Joint"
#define DEMO_JOINT_V1_JOINT_VER_MAJOR       1u
#define DEMO_JOINT_V1_JOINT_VER_MINOR       0u
#define DEMO_JOINT_V1_JOINT_M_SETTARGET     0x0001u
#define DEMO_JOINT_V1_JOINT_M_STOP          0x0002u
#define DEMO_JOINT_V1_JOINT_M_GETSTATE      0x0003u
#define DEMO_JOINT_V1_JOINT_T_STATECHANGED  0x8001u
#define DEMO_JOINT_V1_JOINT_UURI_SETTARGET  "/101/1/1"      /* uProtocol URI path, local authority */
#define DEMO_JOINT_V1_JOINT_MAX_MSG_SIZE    (24u + 48u)   /* header + largest payload */

/* ---- payload structs (field-number order, explicit padding) ------------ */
typedef struct demo_joint_v1_SetTargetRequest {
    float position_rad;             /* 0 */
    float max_velocity;             /* 4 */
} demo_joint_v1_SetTargetRequest;   /* 8 */
_Static_assert(sizeof(demo_joint_v1_SetTargetRequest) == 8, "layout");
_Static_assert(offsetof(demo_joint_v1_SetTargetRequest, max_velocity) == 4, "layout");

typedef struct demo_joint_v1_SetTargetReply {
    int32_t result;                 /* 0 */
    uint8_t _pad0[4];               /* 4 */
} demo_joint_v1_SetTargetReply;     /* 8 */

typedef struct demo_joint_v1_JointState {
    uint64_t seq;                   /* 0  */
    uint64_t timestamp_ns;          /* 8  */
    float    position_rad;          /* 16 */
    float    velocity;              /* 20 */
    struct { uint16_t len; char data[16]; } mode;   /* 24, qmp.max_len = 16 */
    uint8_t  _pad0[6];              /* 42 */
} demo_joint_v1_JointState;         /* 48 */
_Static_assert(sizeof(demo_joint_v1_JointState) == 48, "layout");
_Static_assert(offsetof(demo_joint_v1_JointState, mode) == 24, "layout");

/* Empty messages generate no struct; functions omit the parameter. */

/* ---- client ------------------------------------------------------------ */
/* Return: EOK or errno. *status receives the UCode set by the server (0 = OK).
 * Blocking: yes (MsgSendv). Thread: caller's. Priority: caller's, inherited by server. */
int demo_joint_v1_Joint_connect(qmp_client_t *c, uint16_t instance_id, const qmp_client_cfg_t *cfg);

int demo_joint_v1_Joint_SetTarget(qmp_client_t *c,
                                  const demo_joint_v1_SetTargetRequest *req,
                                  demo_joint_v1_SetTargetReply *rep, int32_t *status);
int demo_joint_v1_Joint_SetTarget_ex(qmp_client_t *c,
                                     const demo_joint_v1_SetTargetRequest *req,
                                     demo_joint_v1_SetTargetReply *rep, int32_t *status,
                                     const qmp_call_opts_t *opts);  /* timeout_ns, up_priority */
int demo_joint_v1_Joint_Stop(qmp_client_t *c);                       /* oneway: returns when server has accepted */
int demo_joint_v1_Joint_GetState(qmp_client_t *c, demo_joint_v1_JointState *rep, int32_t *status);

/* topic StateChanged: callback runs on the thread calling qmp_client_poll()/qmp_client_run(). */
typedef void (*demo_joint_v1_Joint_StateChanged_cb)(void *ctx,
                                                    const demo_joint_v1_JointState *sample,
                                                    uint64_t seq);
int demo_joint_v1_Joint_subscribe_StateChanged(qmp_client_t *c, qmp_sub_t *sub,
                                               demo_joint_v1_Joint_StateChanged_cb cb, void *ctx);
/* qmp_sub_unsubscribe(sub), qmp_client_poll(c, timeout_ns), qmp_client_run(c) are in qmp_client.h */

/* ---- server ------------------------------------------------------------ */
/* Handlers run on a libqmp worker thread at the CALLER's priority (inherited).
 * Return QMP_HANDLED (reply with *out/*status), QMP_DEFERRED (keep req, reply later),
 * or a positive errno (runtime sends MsgError). One-way handlers run after the reply at the
 * worker's base priority and have no out/status. */
typedef struct demo_joint_v1_Joint_ops {
    int  (*SetTarget)(void *ctx, qmp_req_t *req, const demo_joint_v1_SetTargetRequest *in,
                      demo_joint_v1_SetTargetReply *out, int32_t *status);
    int  (*Stop)(void *ctx, const qmp_req_info_t *info);
    int  (*GetState)(void *ctx, qmp_req_t *req, demo_joint_v1_JointState *out, int32_t *status);
    void (*on_cancel)(void *ctx, qmp_req_t *req);           /* deferred req unblocked/disconnected */
    void (*on_client_gone)(void *ctx, pid_t pid);           /* _PULSE_CODE_DISCONNECT, optional   */
} demo_joint_v1_Joint_ops;

int demo_joint_v1_Joint_register(qmp_server_t *s, const demo_joint_v1_Joint_ops *ops, void *ctx);

/* deferred completion — any thread; tolerates the request having been cancelled (returns EINVAL) */
int demo_joint_v1_Joint_SetTarget_reply(qmp_req_t *req, const demo_joint_v1_SetTargetReply *out, int32_t status);
int demo_joint_v1_Joint_GetState_reply (qmp_req_t *req, const demo_joint_v1_JointState *out, int32_t status);

/* publish — any thread; copies *sample into the topic slot and delivers events without holding a lock */
int demo_joint_v1_Joint_publish_StateChanged(qmp_server_t *s, const demo_joint_v1_JointState *sample);

/* reflection blob (also written to joint.reflect.json) */
extern const unsigned char demo_joint_v1_Joint_reflect_json[];
extern const size_t        demo_joint_v1_Joint_reflect_json_len;

#ifdef __cplusplus
}
#endif
#endif
```

Core types from `include/qmp/`: `qmp_client_t`, `qmp_server_t`, `qmp_sub_t`, `qmp_req_t` are
opaque fixed-size storage with `_Static_assert` against the private layout. The server
configuration is `qmp_server_cfg_t` in `<qmp/qmp_server.h>`: transport, `nthreads` (default 4),
listen flags, the work buffer, the deferred pool, the `acl_check`, `on_cancel` and
`on_client_gone` callbacks and the topic storage.

### 4.2 C++ wrapper `joint.qmp.hpp` (excerpt)

Generated next to the C files since 0.3.15, on top of the hand-written
`include/qmp/cpp/qmp.hpp`. Header-only, C++17, no exceptions, no RTTI, no heap; the payload
types are aliases of the C structs, so a C peer and a C++ peer exchange the same bytes.

```cpp
#include <qmp/cpp/qmp.hpp>      // qmp::Status, Result<T>, Client, Server, Subscription<T>, Callback
#include "joint.qmp.h"

namespace demo::joint::v1 {

using SetTargetRequest = ::demo_joint_v1_SetTargetRequest;   // SAME structs, no conversion
using SetTargetReply   = ::demo_joint_v1_SetTargetReply;
using JointState       = ::demo_joint_v1_JointState;

class JointProxy : public qmp::Client {          // owns a qmp_client_t; the destructor disconnects
public:
    qmp::Status connect(uint16_t instance_id = 0, const qmp::ClientConfig& = {}) noexcept;

    qmp::Result<SetTargetReply> SetTarget(const SetTargetRequest&, qmp::CallOptions = {}) noexcept;
    qmp::Status                 Stop(qmp::CallOptions = {}) noexcept;            // one-way
    qmp::Result<JointState>     GetState(qmp::CallOptions = {}) noexcept;

    using StateChangedSubscription = qmp::Subscription<JointState>;
    qmp::Status subscribeStateChanged(StateChangedSubscription&,
                                      StateChangedSubscription::Handler) noexcept;
    // inherited: poll(timeout), reconnect(), connected(), server_generation(), close(), raw()
};

class JointSkeleton {
public:
    // Status::ok(), ::app(ucode), ::errno_(e) or ::deferred()
    virtual qmp::Status SetTarget(qmp::Request&, const SetTargetRequest& in, SetTargetReply& out) = 0;
    virtual void        Stop(const qmp::RequestInfo&) = 0;
    virtual qmp::Status GetState(qmp::Request&, JointState& out) = 0;
    virtual void        onCancel(qmp::Request&) noexcept {}
    virtual void        onClientGone(int32_t pid) noexcept {}

    static void bind(qmp::ServerConfig&) noexcept;       // routes on_cancel / on_client_gone here
    qmp::Status registerOn(qmp::Server&, uint16_t instance_id = 0) noexcept;
    qmp::Status publishStateChanged(const JointState&) noexcept;
    static qmp::Status replySetTarget(qmp::Request&, const SetTargetReply&, int32_t ucode = 0) noexcept;
    static qmp::Status replyGetState (qmp::Request&, const JointState&,     int32_t ucode = 0) noexcept;
};

}  // namespace demo::joint::v1
```

`qmp::Status` carries the transport's errno (`err()`), the handler's application status
(`ucode()`) and, for handlers, a `deferred` tag; `qmp::Result<T>` is a `Status` plus the
reply struct and stays trivially copyable. The skeleton's virtual methods are reached
through static trampolines in the C ops table, which map the returned `Status` to
`QMP_HANDLED` with `*status`, `QMP_DEFERRED`, or the errno.

Where the implementation differs from the first design, and why:

* **Not movable, no `Result<Proxy>` factory.** `Client`, `Server` and `Subscription<T>` hold
  the C object's storage, and the runtime keeps pointers into it (mutexes, the subscription
  table). Moving them would need a heap allocation or a relocatable C object. They are
  declared in place and connected with a member function instead.
* **The subscription is an object the caller owns.** `Subscription<T>` contains the runtime
  state and the sample buffer, so subscribing allocates nothing. Its destructor
  unsubscribes; it must be destroyed before its proxy.
* **Callbacks are bounded.** `qmp::Callback` stores a trivially copyable callable of at most
  32 bytes (a function pointer, or a lambda capturing a few pointers). Anything larger is
  a compile error, not a hidden allocation.
* **`poll(timeout)` keeps the C meaning of zero**, which is to wait without limit.
* **Handlers must not throw.** The trampolines are `noexcept`, because an exception cannot
  cross the C frames of the runtime; a throwing handler ends the process.

`runtime/tests/test_cpp.cpp` runs the interop matrix (C or C++ client against C or C++
server) over every transport of the build, on the target over native message passing too.

---

## 5. Threading and priority model

### 5.1 Server

* `qmp_server_run(s)` spawns `N-1` worker threads and runs the N-th on the caller; all are
  `MsgReceivev`-blocked on the single channel (channel flags: `_NTO_CHF_DISCONNECT |
  _NTO_CHF_UNBLOCK | _NTO_CHF_COID_DISCONNECT`; never `_NTO_CHF_FIXED_PRIORITY` on service
  channels — the explicit `QMP_LISTEN_FIXED_PRIORITY` listen flag exists solely as the
  negative control for the priority-inheritance experiment, V-QNX-041). The channel is always
  created by qmp itself (`ChannelCreate` → `dispatch_create_channel` → `name_attach`,
  V-QNX-039/040) so the flags are identical in both modes.
* In addition, `qmp_server_run` starts one dedicated pulse thread blocked in
  `MsgReceivePulse()` whenever the transport provides it, so `UNBLOCK`/`DISCONNECT` pulses
  are served even when every worker is busy inside a handler (V-QNX-038).
* Choosing N: `N = 1 + max concurrent deferred handlers that block + 1 spare for pulses`,
  capped at the number of CPUs ×2. Default 4. Rationale: a worker blocked inside a handler
  cannot receive; the pulse thread guarantees cancellation, but messages still need a free
  worker.
* **Inheritance needs a free worker.** The kernel raises a worker to its caller's priority
  when the worker *receives* the message. A worker that is busy with a low-priority request
  is not raised when higher-priority callers queue up behind it (measured on QNX 8.0,
  V-QNX-010: a worker serving a priority-8 caller stayed at 8 with callers at 20 and 30
  SEND-blocked; they were then served highest first). With every worker busy, a
  high-priority caller therefore waits for a handler running at someone else's priority.
  Size N so that the highest-priority callers always find a worker in `MsgReceivev` (at
  least one more worker than the number of lower-priority callers that can be in a handler
  at once), and keep handlers short or defer them.
* Base priority: all workers start at the priority of the thread that calls
  `qmp_server_run` (there is no configuration field for it). While a worker holds a received message its priority is the client's,
  higher or lower, and it keeps that priority after the reply until its next receive
  (V-QNX-011); only one-way handlers are put back to the base priority by the runtime.
* Never hold a mutex across `MsgReplyv`, `MsgDeliverEvent`, `MsgSendv`. The subscription
  registry uses a short critical section to snapshot `(rcvid, event)` pairs, then delivers.

### 5.2 Worked example — three clients

Server `joint_service` base priority 10, N = 4. Clients: `logger` (prio 8), `hmi` (prio 20),
`control` (prio 30). Single core to make the scheduling visible.

```
 t0  logger  MsgSend GetState   → T1 inherits 8,  handler runs  @8
 t1  control MsgSend SetTarget  → T2 inherits 30 and PREEMPTS T1 (T1 is @8)      ← no inversion
 t2  T2 replies (MsgReplyv) and blocks in MsgReceivev (it keeps 30 until its next receive)
 t3  hmi     MsgSend GetState   → T3 inherits 20, preempts T1 (@8)
 t4  T3 replies; T1 resumes @8 and finishes logger's request
```

Now a *deferred* case: `control` calls `SetTarget` and the handler defers waiting on a motor
ISR pulse delivered to the service's own worker pool:

```
 t0  control MsgSend SetTarget → T2 @30 returns QMP_DEFERRED, goes back to MsgReceivev @10
     control is REPLY-blocked; its priority is "lent" to nobody — the user's motor thread
     that will complete the request should run ≥ 30. qmp cannot do this for you; DESIGN RULE:
     a deferred handler must hand off to a thread whose priority ≥ the highest caller it serves,
     or read the caller's priority with qmp_req_get_info(req, &info) (info.priority), boost
     explicitly (pthread_setschedprio) and restore after the reply.
 t1  motor pulse → T4 @ pulse priority; user completes with Joint_SetTarget_reply(req,…)
```

This rule is the one thing priority inheritance does *not* cover; the benchmark in W4 measures
it (deferred vs sync under a CPU-hog at prio 15).

### 5.3 Client

* Sync calls run on the caller's thread at the caller's priority; the server inherits it.
* Notification pulses are registered with `SIGEV_PULSE_PRIO_INHERIT` and arrive on a
  private channel created with `_NTO_CHF_FIXED_PRIORITY`. The publisher's priority does not
  reach the subscriber (V-QNX-009), and receiving a pulse does not change the priority of
  the polling thread either. Without the channel flag it did: the thread took the pulse's
  priority and kept it, so a priority-30 control loop made its calls at priority 10 after
  its first notification (found and fixed in 0.4.3). Delivery, the pull and the callback
  all run at the priority of the thread that calls `qmp_client_poll()`, so a subscriber
  that needs prompt updates polls from a thread of the priority it wants.
* No hidden threads (Q3): `qmp_client_poll()` is the only place callbacks and reconnects happen.

### 5.4 Adapter preserving UPriority

| UPriority | value in `hdr.up_priority` | default QNX priority |
|-----------|----------------------------|----------------------|
| CS0 | 1 | 8 |
| CS1 | 2 | 10 |
| CS2 | 3 | 12 |
| CS3 | 4 | 14 |
| CS4 (default for REQUEST) | 5 | 16 |
| CS5 | 6 | 18 |
| CS6 | 7 | 20 |

The adapter sets the sending thread's priority with `pthread_setschedprio` before the call
(so inheritance carries the UPriority into the server) and stamps `hdr.up_priority`. A qmp
server exposing a uP endpoint reads `hdr.up_priority` back when building the RESPONSE. Table is
a `qmp_up_priority_map_t` the integrator can override. Native calls leave `up_priority = 0`.

---

## 6. Error model

Two independent channels, never mixed:

* **Transport/OS errors** → C function return value (`errno`), produced by the kernel
  (`MsgSendv` failures), by `MsgError()` from the runtime, or by argument validation.
* **Application status** → `hdr.status` as a uProtocol `UCode` (verified at tag v1.5.8), returned
  through the `int32_t *status` out-parameter. `status != 0` sets `QMP_F_APP_ERROR` and the reply
  payload may be omitted (`payload_len = 0`).

Mapping used by (a) the client when reporting an errno to a uP adapter, (b) the adapter when
translating a `UStatus` back:

| errno (C return) | UCode (`hdr.status` / UStatus.code) | Situation |
|------------------|--------------------------------------|-----------|
| `EOK` 0 | `OK` 0 | success |
| `ETIMEDOUT` | `DEADLINE_EXCEEDED` 4 | client-side mapping of the server's neutral `ECANCELED` when the client's own deadline passed (§3.3) |
| `EINTR`, `ECANCELED` | `CANCELLED` 1 | signal / explicit cancel; server always replies `ECANCELED` on unblock |
| `EINVAL`, `EMSGSIZE`, `E2BIG` | `INVALID_ARGUMENT` 3 | header/payload validation failed |
| `ERANGE` | `OUT_OF_RANGE` 11 | `len > max_len`, `count > max_count` |
| `ENOENT` | `NOT_FOUND` 5 | `name_open` failed; unknown method/topic |
| `EEXIST` | `ALREADY_EXISTS` 6 | duplicate subscribe / register |
| `EACCES`, `EPERM` | `PERMISSION_DENIED` 7 | secpol channel rule; `qmp.allow_types` / permission level |
| `EAGAIN`, `ENOMEM`, `ENOSPC`, `EMFILE`, `ENFILE` | `RESOURCE_EXHAUSTED` 8 | deferred pool full, shm handle limit |
| `ENOTSUP`, `EPROTO` | `FAILED_PRECONDITION` 9 | major version mismatch at HELLO |
| `ESRCH`, `EBADF`, `ECONNRESET`, `ENOTCONN` | `UNAVAILABLE` 14 | server died / connection gone (client will reconnect) |
| `ENOSYS` | `UNIMPLEMENTED` 12 | `_IO_*` message, method without handler |
| any other errno | `UNKNOWN` 2 | unmapped (`DATA_LOSS` 15 and `INTERNAL` 13 map back to `EIO`) |

QUEUE overflow is not an error: every PULL reply and topic callback carries a `dropped` count.

The reverse direction (UCode → errno) is only used by the adapter and uses the first errno in
each row. `UNAUTHENTICATED` (16) maps to `EACCES` on the way in.

---

## 7. Identifier mapping

Verified against up-spec `v1.5.8` `basics/uri.adoc`: `ue_id` low 16 bits = service id, high
16 bits = instance id; instance `0x0000` is the default; `0xFFFF` is a wildcard;
resources `0x0000–0x7FFF` methods, `0x8000–0xFFFF` topics.

| Concept | uProtocol (UUri / options) | qmp header / IDL | QNX |
|---------|---------------------------|------------------|-----|
| node | `authority_name` ("" = local) | — (single node) | — |
| service type | `ue_id & 0xFFFF` ⇐ `(uprotocol.service_id)` | `service_id` | part of name |
| instance | `ue_id >> 16` (0 = default) | `instance_id` (0 = default) | part of name |
| major version | `ue_version_major` ⇐ `(uprotocol.service_version_major)` | `ver_major` | `/v<major>` suffix |
| minor version | `(uprotocol.service_version_minor)` (not in UUri) | `ver_minor` | negotiated at HELLO |
| method | `resource_id` 0x0000–0x7FFF ⇐ `(uprotocol.method_id)` | `resource_id` | — |
| topic | `resource_id` 0x8000–0xFFFF ⇐ `publish_topic.id` | `resource_id`; pulse code `QMP_PULSE_TOPIC` | `MsgRegisterEvent` handle |
| endpoint | `/101/1/8001` (URI path, upper-case base16, no leading zeros) | — | `name_attach("qmp/0101-0000/v1")` → `/dev/name/local/qmp/0101-0000/v1` |
| permission | `method_permission_level` / `service_permission_level` | checked vs `ConnectClientInfoExt` | secpol type (`allow joint_ctrl_t joint_svc_t:channel connect;`) |

**Deviation note:** the project brief's example name `qmp/0101-0001/v1` uses instance 1 as if
it were the default. uProtocol says the default instance is `0x0000`; qmp follows uProtocol, so
the default name is `qmp/0101-0000/v1` (recorded in ADR-005).

**Per-method access by type (`qmp.allow_types`, since 0.3.13).** A secpol `channel connect`
rule decides who may talk to a service at all; `(qmp.allow_types)` on a method narrows that
to the process types that may call *this* method. For a service that uses the option the
generator emits two functions:

* `<svc>_allow_types_resolve(resolve)` turns the type names into the numeric ids of the
  loaded policy, once, before the server runs. The default resolver is
  `qmp_secpol_type_id()` (`secpol_get_type_id()` on the policy file named by
  `$QMP_SECPOL_FILE`, else the system default file). A name the policy does not know
  matches nobody.
* `<svc>_allow_types_check(ctx, cred, resource_id)` has the signature of the `acl_check`
  hook. A method without the option and every topic is allowed; a restricted method is
  allowed only when `cred->type_id` is one of its resolved ids; otherwise the client gets
  `EACCES`. The caller's type id is the kernel-supplied `_msg_info.type_id`, cached per
  connection with the other credentials.

Enforcement is opt-in: a server installs the generated check as its hook (or calls it from
its own). On a node without a loaded policy every process has type id 0 and no name
resolves, so an enforcing server refuses all restricted methods; this is why it is not on
by default. Generating the policy file itself from the IDL is not done.

Permission levels (`method_permission_level`, VERIFY V-UP-005) are recorded in the
reflection data and not enforced.

---

## 8. Explicit v1 non-goals

* Cross-node communication (Qnet is gone in 8.0; `authority_name` must be empty).
* Protobuf wire encoding on the native path; `maps`, `oneof`, `Any`, nested unbounded
  repeateds, proto2, streaming RPCs — all rejected by the generator with clear errors.
* Dynamic discovery / registry service beyond `/dev/name/local`. No uDiscovery, uSubscription
  or uTwin implementation; the adapter is uP-L1 only.
* Schema evolution beyond additive minor versions (no field removal, no renumbering).
* Encryption or authentication beyond what QNX secpol and `ConnectClientInfoExt` provide.
* Hidden threads in the client library; async futures/coroutines in the C++ layer.
* Zero-copy for *small* messages (the kernel copy is the design); shm bulk transfer is stretch.
* Hot-path heap allocation, formatted logging, or blocking I/O.
* Support for SDP < 8.0, ARMv7, `__QNXNTO__`, io-pkt, APS, PPS.
* Generating Rust, Python or Java bindings.
