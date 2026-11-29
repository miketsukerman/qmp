# Codelab 06 — The same service from C++

**You will:** call the Joint service through the generated C++ proxy, implement it once
more as a C++ skeleton, subscribe to a topic with a lambda, and see that C and C++ peers
are interchangeable because they share the same structs.

**Time:** ~20 min. **Needs:** Codelab 01 (the host build). Everything here runs on the host
over the UDS transport and unchanged on QNX over native message passing.

---

## 1. What the generator adds

For every `.proto`, `protoc-gen-qmp` writes `<stem>.qmp.hpp` next to the C files. It needs
only `include/qmp/cpp/qmp.hpp`, a header-only layer with no exceptions and no heap
allocation, and the C library you already link.

```cpp
#include "joint.qmp.hpp"
namespace joint = demo::joint::v1;     // the proto package becomes the namespace

static_assert(std::is_same<joint::JointState, ::demo_joint_v1_JointState>::value);
```

The payload types are aliases of the C structs. Nothing is converted or copied on the way
in or out, so a C client can call a C++ server and the other way round.

## 2. A client

```cpp
joint::JointProxy proxy;                         // owns the connection; the destructor closes it
qmp::ClientConfig cfg;
cfg.default_timeout = std::chrono::seconds(1);
if (qmp::Status st = proxy.connect(0, cfg); !st) {
    std::fprintf(stderr, "connect: %s\n", std::strerror(st.err()));
    return 1;
}

auto reply = proxy.SetTarget({1.5F, 2.0F});      // qmp::Result<SetTargetReply>
if (reply) {
    std::printf("result=%d\n", reply->result);
} else if (reply.err() != 0) {
    // the call did not complete: ETIMEDOUT, ESRCH (server died), EACCES ...
} else {
    // the handler refused: reply.ucode() is its status, a uProtocol UCode by convention
}
```

A `qmp::Result<T>` is the reply struct plus a `qmp::Status`. The status keeps apart the two
ways a call can fail, which the C API reports as the return value and `*status`: `err()`
is the transport's errno, `ucode()` is what the handler said.

Start the C demo server and try it with the control loop that ships as an example:

```sh
build/host-debug/examples/joint_demo/qmp_joint_server --publish-ms 2 &
build/host-debug/examples/joint_demo/qmp_joint_control --prio 0 --seconds 3
```

```
control: t=1s calls=1000 failed=0 median=8us max=58us late=0 updates=501 dropped=0
```

That is a C++ client against a C server. `--prio 0` leaves the scheduling priority alone,
which a normal user on Linux cannot raise; on the Pi the loop runs at priority 30.

## 3. A topic

```cpp
joint::JointProxy::StateChangedSubscription sub;          // declare it next to the proxy
proxy.subscribeStateChanged(sub, [&](const joint::JointState& st, uint64_t seq, uint64_t dropped) {
    latest = st.position_rad;
    lost += dropped;                                      // never hidden
});
while (running) {
    proxy.poll(std::chrono::milliseconds(100));           // the lambda runs here, on your thread
}
```

Three things are different from what you may expect of a C++ API, each for a reason:

* The subscription is an object you own. It holds the runtime's state and the sample
  buffer, so subscribing allocates nothing. It unsubscribes when it goes out of scope.
* The lambda is stored in 32 bytes inside the subscription. Capture a few pointers or
  references; anything larger fails to compile instead of allocating.
* Callbacks run inside `poll()`, on the thread and at the priority you call it from. The
  library starts no thread of its own on the client side.

Proxies, servers and subscriptions cannot be moved or copied, because the runtime keeps
pointers into them.

## 4. A server

```cpp
class MyJoint final : public joint::JointSkeleton {
    qmp::Status SetTarget(qmp::Request& req, const joint::SetTargetRequest& in,
                          joint::SetTargetReply& out) override {
        if (in.max_velocity <= 0) return qmp::Status::app(3);        // INVALID_ARGUMENT
        target_ = in.position_rad;
        out.result = 0;
        return qmp::Status::ok();
    }
    void Stop(const qmp::RequestInfo&) override { target_ = 0; }     // one-way: no reply
    qmp::Status GetState(qmp::Request&, joint::JointState& out) override { /* fill out */ return qmp::Status::ok(); }
    qmp::Status Burn(qmp::Request&, const joint::BurnRequest&, joint::BurnReply&) override {
        return qmp::Status::errno_(ENOSYS);
    }
    float target_ = 0;
};

alignas(8) static unsigned char workbuf[QMP_SERVER_WORKBUF_SIZE(DEMO_JOINT_V1_JOINT_MAX_MSG_SIZE, 2)];
alignas(8) static unsigned char topicbuf[DEMO_JOINT_V1_JOINT_TOPIC_STORAGE_SIZE];

qmp::ServerConfig cfg{};                 // the C configuration struct
cfg.nthreads = 2;
cfg.workbuf = workbuf;   cfg.workbuf_size = sizeof(workbuf);
cfg.topicbuf = topicbuf; cfg.topicbuf_size = sizeof(topicbuf);
joint::JointSkeleton::bind(cfg);         // routes onCancel()/onClientGone() to the skeleton

qmp::Server server;
MyJoint impl;
server.init(cfg);
impl.registerOn(server);
server.run();                            // until server.stop() from another thread
```

A handler returns `Status::ok()`, `Status::app(ucode)`, `Status::errno_(e)` to fail the
caller's call with an errno, or `Status::deferred()` to answer later with
`JointSkeleton::replySetTarget(req, out)` from any thread (give the server a deferred pool
for that). Handlers run on the server's worker threads, at the caller's priority on QNX,
and must not throw: the frames between the kernel and your method are C.

`impl.publishStateChanged(sample)` publishes from any thread and never waits for a slow
subscriber.

## 5. Check the interchangeability yourself

`runtime/tests/test_cpp.cpp` runs one set of expectations four ways: C++ client and C++
server, C++ client and C server, C client and C++ server, C client and C server, over
every transport of the build.

```sh
build/host-debug/runtime/tests/qmp_core_tests --gtest_filter='*Interop*'
scripts/target-run.sh runtime/tests/qmp_core_tests --gtest_filter='*Interop*'   # adds .../qnx on the Pi
```

`qmpctl describe Joint` and `qmpctl call Joint GetState` work against the C++ server as
well: the skeleton registers the same descriptor and reflection data as the C ops table.

## What you learned

* `<stem>.qmp.hpp` gives a typed proxy and skeleton over the same C structs and the same
  wire format.
* `qmp::Status` separates "the call failed" from "the handler said no".
* No allocation, no hidden thread and no exception on the path of a call.
* What the wrappers cost is measured by `bench/latency_cpp.cpp`
  ([BENCHMARKS](../BENCHMARKS.md#what-the-c-layer-costs)).

---

Back to [Codelab 05](05-priority-inversion.md) · [README](../../README.md)
