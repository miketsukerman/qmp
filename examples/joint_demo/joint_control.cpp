// SPDX-License-Identifier: Apache-2.0
//
// The demo's control loop, in C++ over the generated joint.qmp.hpp: a high-priority client
// that commands the joint at a fixed rate, listens to StateChanged for feedback, and prints
// a live readout of its call latency once per second. The server is the C qmp_joint_server,
// so this is also the C++ client x C server corner of the interop matrix on the target.
//
// Usage: qmp_joint_control [--transport qnx|uds] [--seconds N] [--period-us US] [--prio P]
//   --seconds N     run for N seconds (default 10)
//   --period-us US  one SetTarget every US microseconds (default 1000 = 1 kHz)
//   --prio P        SCHED_RR priority of the loop (default 30; 0 = leave it alone)
//
// Each second: calls made, median and maximum round trip, deadlines missed by more than one
// period, StateChanged updates received. A server death is reported; the loop reconnects
// and carries on. The last line is "PASS control" when the final full second made at least
// 90 % of its calls and every call of that second succeeded, and the loop still runs at the
// priority it set for itself, else "FAIL control".
#include <qmp/cpp/qmp.hpp>
#include <qmp/qmp_transport.h>

#include <pthread.h>
#include <sched.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "joint.qmp.hpp"

namespace {

using Clock = std::chrono::steady_clock;
using std::chrono::duration_cast;
using std::chrono::microseconds;
using std::chrono::nanoseconds;
namespace joint = demo::joint::v1;

constexpr std::size_t kMaxPerSecond = 20000;

struct Window {
    std::array<uint32_t, kMaxPerSecond> lat_us{}; // filled before the loop starts: no heap
    std::size_t calls = 0;
    std::size_t failures = 0;
    std::size_t late = 0;
    std::size_t updates = 0;
    uint64_t dropped = 0;
};

int usage(const char *argv0) {
    std::fprintf(stderr,
                 "usage: %s [--transport qnx|uds] [--seconds N] [--period-us US] [--prio P]\n",
                 argv0);
    return 2;
}

} // namespace

int main(int argc, char **argv) {
    const char *tr_name = nullptr;
    long seconds = 10;
    long period_us = 1000;
    long prio = 30;
    for (int i = 1; i < argc; i++) {
        if (i + 1 >= argc) {
            return usage(argv[0]);
        }
        const char *a = argv[i];
        const char *v = argv[++i];
        if (std::strcmp(a, "--transport") == 0) {
            tr_name = v;
        } else if (std::strcmp(a, "--seconds") == 0) {
            seconds = std::atol(v);
        } else if (std::strcmp(a, "--period-us") == 0) {
            period_us = std::atol(v);
        } else if (std::strcmp(a, "--prio") == 0) {
            prio = std::atol(v);
        } else {
            return usage(argv[0]);
        }
    }
    if (seconds < 1 || seconds > 3600 || period_us < 50 || period_us > 1000000 || prio < 0 ||
        prio > 255) {
        return usage(argv[0]);
    }
    const qmp_transport_t *tr =
        tr_name != nullptr ? qmp_transport_by_name(tr_name) : qmp_transport_default();
    if (tr == nullptr || std::strcmp(tr->name, "fake") == 0) {
        std::fprintf(stderr, "joint_control: transport \"%s\" cannot reach another process\n",
                     tr_name != nullptr ? tr_name : "fake");
        return 2;
    }
    if (prio > 0) {
        sched_param sp{};
        sp.sched_priority = static_cast<int>(prio);
        const int rc = pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
        if (rc != 0) {
            std::fprintf(stderr, "joint_control: cannot run at priority %ld: %s\n", prio,
                         std::strerror(rc));
            return 1;
        }
    }

    qmp::ClientConfig cfg;
    cfg.transport = tr;
    cfg.default_timeout = std::chrono::seconds(1);
    cfg.reconnect_initial_ms = 20;
    cfg.reconnect_max_ms = 200;
    cfg.reconnect_attempts = 50;
    joint::JointProxy proxy;
    qmp::Status st = proxy.connect(0, cfg);
    if (!st) {
        std::fprintf(stderr, "joint_control: connect failed: %d (%s)\n", st.err(),
                     std::strerror(st.err()));
        return 1;
    }
    std::printf("control: connected version=%s build=%s transport=%s priority=%ld period_us=%ld "
                "generation=%" PRIu32 "\n",
                qmp_build_version(), qmp_build_id(), tr->name, prio, period_us,
                proxy.server_generation());

    static Window w; // static: the latency window is too large for the stack
    joint::JointProxy::StateChangedSubscription feedback;
    st = proxy.subscribeStateChanged(feedback,
                                     [](const joint::JointState &, uint64_t, uint64_t dropped) {
                                         w.updates++;
                                         w.dropped += dropped;
                                     });
    if (!st) {
        std::fprintf(stderr, "joint_control: subscribe failed: %d (%s)\n", st.err(),
                     std::strerror(st.err()));
        return 1;
    }

    const nanoseconds period = microseconds(period_us);
    const auto expected_per_s = static_cast<std::size_t>(1000000 / period_us);
    const Clock::time_point start = Clock::now();
    Clock::time_point next = start;
    Clock::time_point second_end = start + std::chrono::seconds(1);
    long second = 0;
    bool last_ok = false;
    uint64_t n = 0;
    while (second < seconds) {
        // Wait for the next deadline inside poll(), so feedback is handled as it arrives.
        next += period;
        for (;;) {
            const nanoseconds left = duration_cast<nanoseconds>(next - Clock::now());
            if (left <= nanoseconds(0)) {
                break;
            }
            const qmp::Status ps = proxy.poll(left);
            if (ps.err() == ESRCH) {
                break; // the call below reports it and reconnects
            }
        }
        if (Clock::now() - next > period) {
            w.late++;
            next = Clock::now(); // never a burst of catch-up calls
        }

        joint::SetTargetRequest req{};
        req.position_rad = std::sin(static_cast<float>(n++) * 0.002F);
        req.max_velocity = 2.0F;
        const Clock::time_point t0 = Clock::now();
        const auto reply = proxy.SetTarget(req);
        const auto us = duration_cast<microseconds>(Clock::now() - t0).count();
        if (reply) {
            if (w.calls < kMaxPerSecond) {
                w.lat_us[w.calls] = static_cast<uint32_t>(std::min<long long>(us, UINT32_MAX));
            }
            w.calls++;
        } else {
            w.failures++;
            if (!proxy.connected()) {
                std::printf("control: server gone (err=%d %s), reconnecting\n", reply.err(),
                            std::strerror(reply.err()));
                const qmp::Status rs = proxy.reconnect();
                std::printf("control: reconnect -> %d (%s) generation=%" PRIu32 "\n", rs.err(),
                            std::strerror(rs.err()), proxy.server_generation());
                next = Clock::now();
            }
        }

        if (Clock::now() >= second_end) {
            second++;
            const std::size_t m = std::min(w.calls, kMaxPerSecond);
            std::sort(w.lat_us.begin(), w.lat_us.begin() + static_cast<std::ptrdiff_t>(m));
            std::printf("control: t=%lds calls=%zu failed=%zu median=%" PRIu32 "us max=%" PRIu32
                        "us late=%zu updates=%zu dropped=%" PRIu64 "\n",
                        second, w.calls, w.failures, m > 0 ? w.lat_us[m / 2] : 0U,
                        m > 0 ? w.lat_us[m - 1] : 0U, w.late, w.updates, w.dropped);
            std::fflush(stdout);
            last_ok = w.failures == 0 && w.calls * 10 >= expected_per_s * 9;
            w.calls = 0;
            w.failures = 0;
            w.late = 0;
            w.updates = 0;
            w.dropped = 0;
            second_end += std::chrono::seconds(1);
        }
    }
    (void)feedback.reset();
    if (prio > 0) {
        // Receiving topic notifications must leave this thread's priority alone: every call
        // above was meant to be made, and inherited by the server, at `prio`.
        sched_param now_sp{};
        int policy = 0;
        (void)pthread_getschedparam(pthread_self(), &policy, &now_sp);
        std::printf("control: priority after %ld s of polling and calling: %d (set: %ld)\n",
                    seconds, now_sp.sched_priority, prio);
        last_ok = last_ok && now_sp.sched_priority == static_cast<int>(prio);
    }
    std::printf("%s control\n", last_ok ? "PASS" : "FAIL");
    return last_ok ? 0 : 1;
}
