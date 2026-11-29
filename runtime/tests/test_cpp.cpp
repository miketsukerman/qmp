// SPDX-License-Identifier: Apache-2.0
// The C++ layer (include/qmp/cpp/qmp.hpp + generated joint.qmp.hpp) and the interop matrix:
// C or C++ client against C or C++ server, over every transport this build has (fake and
// uds on the host; fake, uds and native message passing on QNX).
#include <gtest/gtest.h>

#include <qmp/cpp/qmp.hpp>
#include <qmp/qmp_transport.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "joint.qmp.hpp"

namespace {

using namespace std::chrono_literals;
namespace joint = demo::joint::v1;

// The wrappers add no state to the payloads: the C++ names ARE the C structs.
static_assert(std::is_same<joint::JointState, ::demo_joint_v1_JointState>::value, "same struct");
static_assert(std::is_trivially_copyable<qmp::Result<joint::JointState>>::value, "POD result");
static_assert(!std::is_copy_constructible<joint::JointProxy>::value, "proxy owns its client");
static_assert(!std::is_move_constructible<qmp::Subscription<joint::JointState>>::value,
              "the runtime points into the subscription");

constexpr int32_t kUcodeInvalidArgument = 3;

void set_mode(joint::JointState &st, const char *mode) {
    const size_t n = std::strlen(mode);
    st.mode.len = static_cast<uint16_t>(n);
    std::memcpy(st.mode.data, mode, n);
}

// ---- C++ server ---------------------------------------------------------------------------

class CppJoint final : public joint::JointSkeleton {
  public:
    qmp::Status SetTarget(qmp::Request &req, const joint::SetTargetRequest &in,
                          joint::SetTargetReply &out) override {
        calls++;
        if (in.max_velocity < 0.0F) {
            return qmp::Status::errno_(EXDEV); // the call itself fails at the client
        }
        if (in.max_velocity == 0.0F) {
            out.result = -1; // must not reach the client
            return qmp::Status::app(kUcodeInvalidArgument);
        }
        if (in.max_velocity > 100.0F) { // answered later by the test through replySetTarget()
            std::lock_guard<std::mutex> lock(mu);
            parked = req.raw();
            return qmp::Status::deferred();
        }
        std::lock_guard<std::mutex> lock(mu);
        position = in.position_rad;
        out.result = static_cast<int32_t>(req.info().up_priority);
        return qmp::Status::ok();
    }
    void Stop(const qmp::RequestInfo &info) override {
        stop_up_priority = info.up_priority;
        stops++;
    }
    qmp::Status GetState(qmp::Request &, joint::JointState &out) override {
        std::lock_guard<std::mutex> lock(mu);
        out.seq = 7;
        out.position_rad = position;
        set_mode(out, "cpp");
        return qmp::Status::ok();
    }
    qmp::Status Burn(qmp::Request &, const joint::BurnRequest &in, joint::BurnReply &out) override {
        out.iterations = in.duration_ms;
        return qmp::Status::ok();
    }
    void onCancel(qmp::Request &) noexcept override { cancels++; }

    std::mutex mu;
    float position = 0.0F;
    qmp_req_t *parked = nullptr;
    std::atomic<int> calls{0};
    std::atomic<int> stops{0};
    std::atomic<int> stop_up_priority{-1};
    std::atomic<int> cancels{0};
};

// ---- C server -----------------------------------------------------------------------------

struct CJoint {
    std::mutex mu;
    float position = 0.0F;
    std::atomic<int> stops{0};
};

int c_set_target(void *ctx, qmp_req_t *, const demo_joint_v1_SetTargetRequest *in,
                 demo_joint_v1_SetTargetReply *out, int32_t *status) {
    auto *m = static_cast<CJoint *>(ctx);
    if (in->max_velocity < 0.0F) {
        return EXDEV;
    }
    if (in->max_velocity == 0.0F) {
        *status = kUcodeInvalidArgument;
        return QMP_HANDLED;
    }
    std::lock_guard<std::mutex> lock(m->mu);
    m->position = in->position_rad;
    out->result = 0;
    return QMP_HANDLED;
}
int c_stop(void *ctx, const qmp_req_info_t *) {
    static_cast<CJoint *>(ctx)->stops++;
    return QMP_HANDLED;
}
int c_get_state(void *ctx, qmp_req_t *, demo_joint_v1_JointState *out, int32_t *) {
    auto *m = static_cast<CJoint *>(ctx);
    std::lock_guard<std::mutex> lock(m->mu);
    out->seq = 7;
    out->position_rad = m->position;
    set_mode(*out, "c");
    return QMP_HANDLED;
}

// ---- fixture ------------------------------------------------------------------------------

// One server per test, C or C++, on its own instance id so that tests never share a name.
class Interop : public ::testing::TestWithParam<const char *> {
  protected:
    static constexpr int kThreads = 2;
    alignas(8) unsigned char workbuf_[QMP_SERVER_WORKBUF_SIZE(DEMO_JOINT_V1_JOINT_MAX_MSG_SIZE,
                                                              kThreads)]{};
    alignas(8) unsigned char topicbuf_[DEMO_JOINT_V1_JOINT_TOPIC_STORAGE_SIZE]{};
    qmp_req_t pool_[2]{};
    const qmp_transport_t *tr_ = nullptr;
    uint16_t instance_ = 0;
    qmp::Server server_;
    CppJoint cpp_;
    CJoint c_;
    demo_joint_v1_Joint_ops c_ops_{};
    std::thread runner_;

    void SetUp() override {
        tr_ = qmp_transport_by_name(GetParam());
        ASSERT_NE(tr_, nullptr) << GetParam();
        static std::atomic<uint16_t> next{0x0C00};
        instance_ = ++next;
    }

    void start(bool cpp_server) {
        qmp::ServerConfig cfg{};
        cfg.transport = tr_;
        cfg.nthreads = kThreads;
        cfg.workbuf = workbuf_;
        cfg.workbuf_size = sizeof(workbuf_);
        cfg.topicbuf = topicbuf_;
        cfg.topicbuf_size = sizeof(topicbuf_);
        cfg.deferred_pool = pool_;
        cfg.deferred_count = 2;
        if (cpp_server) {
            joint::JointSkeleton::bind(cfg);
        }
        ASSERT_TRUE(server_.init(cfg));
        if (cpp_server) {
            ASSERT_TRUE(cpp_.registerOn(server_, instance_));
        } else {
            c_ops_.SetTarget = c_set_target;
            c_ops_.Stop = c_stop;
            c_ops_.GetState = c_get_state;
            ASSERT_EQ(demo_joint_v1_Joint_register(server_.raw(), instance_, &c_ops_, &c_), EOK);
        }
        runner_ = std::thread([this] { EXPECT_TRUE(server_.run()); });
    }

    void TearDown() override {
        if (runner_.joinable()) {
            EXPECT_TRUE(server_.stop());
            runner_.join();
        }
        EXPECT_TRUE(server_.close());
    }

    qmp::ClientConfig client_cfg() const {
        qmp::ClientConfig cfg;
        cfg.transport = tr_;
        cfg.default_timeout = 5s;
        return cfg;
    }

    template <class Pred> static bool eventually(Pred pred) {
        for (int i = 0; i < 500 && !pred(); i++) {
            std::this_thread::sleep_for(2ms);
        }
        return pred();
    }

    // The same expectations for either server; `mode` says which one answered.
    void exercise_cpp_client(const char *mode) {
        joint::JointProxy proxy;
        ASSERT_FALSE(proxy.connected());
        ASSERT_TRUE(proxy.connect(instance_, client_cfg()));
        EXPECT_TRUE(proxy.connected());
        EXPECT_EQ(proxy.server_generation(), server_.generation());
        EXPECT_EQ(proxy.server_minor(), DEMO_JOINT_V1_JOINT_VER_MINOR);

        auto set = proxy.SetTarget({1.25F, 2.0F});
        ASSERT_TRUE(set) << set.err();
        EXPECT_EQ(set->result, 0);
        auto st = proxy.GetState();
        ASSERT_TRUE(st.is_ok());
        EXPECT_FLOAT_EQ(st->position_rad, 1.25F);
        EXPECT_EQ(st.value.seq, 7u);
        EXPECT_EQ(std::string(st->mode.data, st->mode.len), mode);

        // Application status: the call completed, ucode says why the handler refused.
        set = proxy.SetTarget({9.0F, 0.0F});
        EXPECT_FALSE(set);
        EXPECT_EQ(set.err(), 0);
        EXPECT_EQ(set.ucode(), kUcodeInvalidArgument);
        // Transport-level error from the handler: err is set and the value is zeroed.
        set = proxy.SetTarget({9.0F, -1.0F});
        EXPECT_EQ(set.err(), EXDEV);
        EXPECT_EQ(set.value.result, 0);
        st = proxy.GetState();
        ASSERT_TRUE(st);
        EXPECT_FLOAT_EQ(st->position_rad, 1.25F); // neither refused call moved the joint

        EXPECT_TRUE(proxy.Stop());
        EXPECT_TRUE(proxy.close());
        EXPECT_FALSE(proxy.connected());
        EXPECT_TRUE(proxy.close()); // idempotent
    }

    void exercise_c_client(const char *mode) {
        qmp_client_t c;
        const qmp_client_cfg_t cfg = client_cfg().to_c();
        ASSERT_EQ(demo_joint_v1_Joint_connect(&c, instance_, &cfg), EOK);
        demo_joint_v1_SetTargetRequest req{1.25F, 2.0F};
        demo_joint_v1_SetTargetReply rep{};
        demo_joint_v1_JointState st{};
        int32_t status = -1;
        ASSERT_EQ(demo_joint_v1_Joint_SetTarget(&c, &req, &rep, &status), EOK);
        EXPECT_EQ(status, 0);
        ASSERT_EQ(demo_joint_v1_Joint_GetState(&c, &st, &status), EOK);
        EXPECT_FLOAT_EQ(st.position_rad, 1.25F);
        EXPECT_EQ(std::string(st.mode.data, st.mode.len), mode);
        req.max_velocity = 0.0F;
        EXPECT_EQ(demo_joint_v1_Joint_SetTarget(&c, &req, &rep, &status), EOK);
        EXPECT_EQ(status, kUcodeInvalidArgument);
        req.max_velocity = -1.0F;
        EXPECT_EQ(demo_joint_v1_Joint_SetTarget(&c, &req, &rep, &status), EXDEV);
        EXPECT_EQ(demo_joint_v1_Joint_Stop(&c), EOK);
        EXPECT_EQ(qmp_client_close(&c), EOK);
    }
};

TEST_P(Interop, CppClientCppServer) {
    start(true);
    exercise_cpp_client("cpp");
    EXPECT_TRUE(eventually([this] { return cpp_.stops.load() == 1; }));
    EXPECT_EQ(cpp_.calls.load(), 3);
}

TEST_P(Interop, CppClientCServer) {
    start(false);
    exercise_cpp_client("c");
    EXPECT_TRUE(eventually([this] { return c_.stops.load() == 1; }));
}

TEST_P(Interop, CClientCppServer) {
    start(true);
    exercise_c_client("cpp");
    EXPECT_TRUE(eventually([this] { return cpp_.stops.load() == 1; }));
}

TEST_P(Interop, CClientCServer) {
    start(false);
    exercise_c_client("c");
    EXPECT_TRUE(eventually([this] { return c_.stops.load() == 1; }));
}

// CallOptions reach the wire (up_priority) and bound the call (timeout).
TEST_P(Interop, CallOptionsCarryPriorityAndTimeout) {
    start(true);
    joint::JointProxy proxy;
    ASSERT_TRUE(proxy.connect(instance_, client_cfg()));
    qmp::CallOptions opts;
    opts.up_priority = 5;
    auto set = proxy.SetTarget({0.5F, 1.0F}, opts);
    ASSERT_TRUE(set);
    EXPECT_EQ(set->result, 5); // the C++ handler echoes req.info().up_priority
    EXPECT_TRUE(proxy.Stop(opts));
    EXPECT_TRUE(eventually([this] { return cpp_.stop_up_priority.load() == 5; }));

    // A deferred request that nobody answers: the caller's timeout ends the call, and the
    // skeleton hears about the cancellation through bind().
    opts.timeout = 50ms;
    const auto t0 = std::chrono::steady_clock::now();
    set = proxy.SetTarget({0.5F, 1000.0F}, opts);
    EXPECT_EQ(set.err(), ETIMEDOUT);
    EXPECT_GE(std::chrono::steady_clock::now() - t0, 40ms);
    EXPECT_TRUE(eventually([this] { return cpp_.cancels.load() == 1; }));
}

// Status::deferred(): the handler parks the request and another thread answers it.
TEST_P(Interop, DeferredReplyThroughTheSkeleton) {
    start(true);
    joint::JointProxy proxy;
    ASSERT_TRUE(proxy.connect(instance_, client_cfg()));
    std::thread answer([this] {
        ASSERT_TRUE(eventually([this] {
            std::lock_guard<std::mutex> lock(cpp_.mu);
            return cpp_.parked != nullptr;
        }));
        qmp::Request req(cpp_.parked);
        joint::SetTargetReply out{};
        out.result = 99;
        EXPECT_TRUE(joint::JointSkeleton::replySetTarget(req, out));
    });
    auto set = proxy.SetTarget({0.5F, 1000.0F});
    answer.join();
    ASSERT_TRUE(set) << set.err();
    EXPECT_EQ(set->result, 99);
    EXPECT_EQ(cpp_.cancels.load(), 0);
}

// Topics: publish from the skeleton, receive in a qmp::Subscription through poll().
TEST_P(Interop, SubscriptionDeliversPublishedSamples) {
    start(true);
    joint::JointProxy proxy;
    ASSERT_TRUE(proxy.connect(instance_, client_cfg()));
    struct Seen {
        int updates = 0;
        uint64_t last_seq = 0;
        uint64_t dropped = 0;
        float position = 0.0F;
    } seen;
    {
        joint::JointProxy::StateChangedSubscription sub;
        EXPECT_FALSE(sub.active());
        ASSERT_TRUE(proxy.subscribeStateChanged(
            sub, [&seen](const joint::JointState &st, uint64_t seq, uint64_t dropped) {
                seen.updates++;
                seen.last_seq = seq;
                seen.dropped += dropped;
                seen.position = st.position_rad;
            }));
        EXPECT_TRUE(sub.active());
        // One subscription object is one subscription.
        EXPECT_EQ(
            proxy.subscribeStateChanged(sub, [](const joint::JointState &, uint64_t, uint64_t) {})
                .err(),
            EBUSY);
        EXPECT_EQ(proxy.poll(1ms).err(), ETIMEDOUT); // nothing published yet

        for (int i = 1; i <= 3; i++) {
            joint::JointState st{};
            st.seq = static_cast<uint64_t>(i);
            st.position_rad = 0.5F * static_cast<float>(i);
            ASSERT_TRUE(cpp_.publishStateChanged(st));
            const int want = i;
            for (int tries = 0; tries < 50 && seen.updates < want; tries++) {
                (void)proxy.poll(100ms);
            }
            ASSERT_EQ(seen.updates, want);
            EXPECT_EQ(seen.last_seq, static_cast<uint64_t>(i));
            EXPECT_FLOAT_EQ(seen.position, 0.5F * static_cast<float>(i));
        }
        EXPECT_EQ(seen.dropped, 0u);
        EXPECT_TRUE(sub.reset());
        EXPECT_FALSE(sub.active());
        EXPECT_TRUE(sub.reset()); // idempotent
    }
    // After the subscription is gone a publish reaches nobody and nothing is delivered.
    joint::JointState st{};
    ASSERT_TRUE(cpp_.publishStateChanged(st));
    EXPECT_EQ(proxy.poll(20ms).err(), EINVAL); // no active subscription left
    EXPECT_EQ(seen.updates, 3);
}

// A proxy whose server dies reports ESRCH and reconnects to the next generation.
TEST_P(Interop, ProxyReconnectsAfterServerRestart) {
    start(true);
    joint::JointProxy proxy;
    qmp::ClientConfig cfg = client_cfg();
    cfg.reconnect_initial_ms = 5;
    cfg.reconnect_max_ms = 50;
    cfg.reconnect_attempts = 100;
    ASSERT_TRUE(proxy.connect(instance_, cfg));
    const uint32_t gen = proxy.server_generation();
    ASSERT_TRUE(proxy.GetState());

    ASSERT_TRUE(server_.stop());
    runner_.join();
    ASSERT_TRUE(server_.close());
    EXPECT_EQ(proxy.GetState().err(), ESRCH);
    EXPECT_FALSE(proxy.connected());

    start(true);
    ASSERT_TRUE(proxy.reconnect());
    EXPECT_TRUE(proxy.connected());
    EXPECT_NE(proxy.server_generation(), gen);
    EXPECT_TRUE(proxy.GetState());
}

std::vector<const char *> transports() {
    std::vector<const char *> out;
    for (const char *name : {"fake", "uds", "qnx"}) {
        if (qmp_transport_by_name(name) != nullptr) {
            out.push_back(name);
        }
    }
    return out;
}

INSTANTIATE_TEST_SUITE_P(Transports, Interop, ::testing::ValuesIn(transports()),
                         [](const ::testing::TestParamInfo<const char *> &info) {
                             return std::string(info.param);
                         });

// ---- pieces of qmp.hpp --------------------------------------------------------------------

TEST(CppStatus, DistinguishesTransportErrorsFromApplicationStatus) {
    EXPECT_TRUE(qmp::Status::ok());
    EXPECT_TRUE(qmp::Status{}.is_ok());
    const qmp::Status app = qmp::Status::app(7);
    EXPECT_FALSE(app);
    EXPECT_EQ(app.err(), 0);
    EXPECT_EQ(app.ucode(), 7);
    const qmp::Status err = qmp::Status::errno_(ETIMEDOUT);
    EXPECT_FALSE(err);
    EXPECT_EQ(err.err(), ETIMEDOUT);
    EXPECT_FALSE(qmp::Status::deferred().is_ok());
    EXPECT_TRUE(qmp::Status::deferred().is_deferred());

    int32_t status = -1;
    EXPECT_EQ(qmp::detail::handler_result(qmp::Status::ok(), &status), QMP_HANDLED);
    EXPECT_EQ(status, 0);
    EXPECT_EQ(qmp::detail::handler_result(qmp::Status::app(7), &status), QMP_HANDLED);
    EXPECT_EQ(status, 7);
    status = -1;
    EXPECT_EQ(qmp::detail::handler_result(qmp::Status::errno_(EIO), &status), EIO);
    EXPECT_EQ(qmp::detail::handler_result(qmp::Status::deferred(), &status), QMP_DEFERRED);
    EXPECT_EQ(status, -1); // untouched when there is no immediate reply
}

TEST(CppCallback, HoldsSmallCallablesWithoutAllocating) {
    qmp::Callback<int(int)> empty;
    EXPECT_FALSE(empty);
    int base = 40;
    qmp::Callback<int(int)> add = [&base](int x) { return base + x; };
    ASSERT_TRUE(add);
    EXPECT_EQ(add(2), 42);
    base = 1;
    qmp::Callback<int(int)> copy = add; // trivially copyable: copies share the captures
    EXPECT_EQ(copy(2), 3);
    qmp::Callback<int(int)> fn = +[](int x) { return x * 2; };
    EXPECT_EQ(fn(21), 42);
    static_assert(sizeof(qmp::Callback<void()>) <= 48, "32 bytes of storage and one pointer");
}

TEST(CppOptions, ConvertToTheCStructs) {
    qmp::CallOptions opts;
    opts.timeout = 3ms;
    opts.up_priority = 4;
    const qmp_call_opts_t c = opts.to_c();
    EXPECT_EQ(c.timeout_ns, 3000000u);
    EXPECT_EQ(c.up_priority, 4);
    qmp::ClientConfig cfg;
    cfg.default_timeout = 2s;
    cfg.reconnect_attempts = 9;
    const qmp_client_cfg_t cc = cfg.to_c();
    EXPECT_EQ(cc.default_timeout_ns, 2000000000u);
    EXPECT_EQ(cc.reconnect_attempts, 9u);
    EXPECT_EQ(cc.transport, nullptr);
}

TEST(CppProxy, CallsOnAnUnconnectedProxyFailCleanly) {
    joint::JointProxy proxy;
    EXPECT_EQ(proxy.GetState().err(), ENOTCONN);
    EXPECT_EQ(proxy.Stop().err(), ENOTCONN);
    qmp::ClientConfig cfg;
    cfg.transport = qmp_transport_fake();
    EXPECT_EQ(proxy.connect(0x0BFF, cfg).err(), ENOENT); // nobody serves this instance
    EXPECT_FALSE(proxy.connected());
}

} // namespace
