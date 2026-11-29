// SPDX-License-Identifier: Apache-2.0
//
// Cost of the C++ layer: the 16-byte echo call of bench/latency.c, once through the
// generated C stub against a C ops table and once through EchoProxy against an
// EchoSkeleton, in the same process and under the same conditions. The wrappers are inline
// calls around the C functions (plus one virtual call in the skeleton), so the two should
// agree to within the noise of the measurement.
//
// Usage: qmp_bench_latency_cpp [--transport qnx|uds] [--calls N] [--warmup N] [--csv]
//                              [--no-rt]
// Pin it to one CPU like the C benchmark (`on -C <cpu>`). Prints two lines, labelled
// <transport>-rtt-16-c and <transport>-rtt-16-cpp, as "result:" lines or as rows with the
// columns of `qmp_bench_latency --csv-header`.
#include <qmp/cpp/qmp.hpp>
#include <qmp/qmp_transport.h>

#include <pthread.h>
#include <sched.h>

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <thread>
#include <vector>

#ifdef __QNXNTO__
#include <sys/neutrino.h>
#include <sys/syspage.h>
#endif

#include "echo.qmp.hpp"

namespace {

namespace echo = bench::echo::v1;

constexpr int kPrioServer = 10;
constexpr int kPrioClient = 30;
bool g_no_rt = false;

uint64_t mono_ns() {
    timespec ts{};
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}
uint64_t cpu_ns() {
    timespec ts{};
    (void)clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}
#ifdef __QNXNTO__
const char *const kClock = "ClockCycles";
uint64_t g_cps = 1;
uint64_t stamp() {
    return ClockCycles();
}
uint64_t stamp_to_ns(uint64_t c) {
    return (c / g_cps) * 1000000000ULL + ((c % g_cps) * 1000000000ULL) / g_cps;
}
#else
const char *const kClock = "clock_gettime";
uint64_t stamp() {
    return mono_ns();
}
uint64_t stamp_to_ns(uint64_t ns) {
    return ns;
}
#endif

bool set_self_priority(int prio) {
    if (g_no_rt) {
        return true;
    }
    sched_param sp{};
    sp.sched_priority = prio;
    return pthread_setschedparam(pthread_self(), SCHED_RR, &sp) == 0;
}

// ---- the two servers ------------------------------------------------------------------------

int c_echo16(void *, qmp_req_t *, const bench_echo_v1_Blob16 *in, bench_echo_v1_Blob16 *out,
             int32_t *status) {
    std::memcpy(out, in, sizeof(*out));
    *status = 0;
    return QMP_HANDLED;
}

class CppEcho final : public echo::EchoSkeleton {
  public:
    qmp::Status Echo16(qmp::Request &, const echo::Blob16 &in, echo::Blob16 &out) override {
        out = in;
        return qmp::Status::ok();
    }
    qmp::Status Echo1K(qmp::Request &, const echo::Blob1K &in, echo::Blob1K &out) override {
        out = in;
        return qmp::Status::ok();
    }
    qmp::Status Echo16K(qmp::Request &, const echo::Blob16K &in, echo::Blob16K &out) override {
        out = in;
        return qmp::Status::ok();
    }
    qmp::Status Echo64K(qmp::Request &, const echo::Blob64K &in, echo::Blob64K &out) override {
        out = in;
        return qmp::Status::ok();
    }
};

alignas(8) unsigned char g_workbuf[QMP_SERVER_WORKBUF_SIZE(BENCH_ECHO_V1_ECHO_MAX_MSG_SIZE, 1)];

struct Numbers {
    std::vector<uint64_t> lat;
    uint64_t elapsed_ns = 0;
    uint64_t cpu_ns = 0;
};

void report(const char *label, const qmp_transport_t *tr, long calls, long warmup, Numbers &n,
            bool csv) {
    double sum = 0.0;
    long over = 0;
    for (uint64_t v : n.lat) {
        sum += static_cast<double>(v);
        over += v > 1000000ULL ? 1 : 0;
    }
    const double mean = sum / static_cast<double>(calls);
    double var = 0.0;
    for (uint64_t v : n.lat) {
        var += (static_cast<double>(v) - mean) * (static_cast<double>(v) - mean);
    }
    const double stddev = std::sqrt(var / static_cast<double>(calls));
    std::sort(n.lat.begin(), n.lat.end());
    auto pct = [&](unsigned permille) {
        const size_t idx = (static_cast<size_t>(calls) * permille + 999U) / 1000U;
        return n.lat[idx == 0 ? 0 : idx - 1];
    };
    const double cps = static_cast<double>(calls) * 1e9 / static_cast<double>(n.elapsed_ns);
    std::printf(csv ? "%s,%s,%s,%s,%s,16,%ld,%ld,0,0,0,5,0,1,%d,8,15,%d,%" PRIu64 ",%" PRIu64
                      ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
                      ",%.0f,%.0f,%ld,%.0f,%" PRIu64 ",0,0\n"
                    : "result: label=%s version=%s build=%s transport=%s clock=%s size_bytes=16 "
                      "calls=%ld warmup=%ld prio_server=%d prio_client=%d elapsed_ms=%" PRIu64
                      " min_ns=%" PRIu64 " p50_ns=%" PRIu64 " p90_ns=%" PRIu64 " p99_ns=%" PRIu64
                      " p999_ns=%" PRIu64 " max_ns=%" PRIu64 " mean_ns=%.0f stddev_ns=%.0f "
                      "over_1ms=%ld calls_per_s=%.0f cpu_ns_per_call=%" PRIu64 "\n",
                label, qmp_build_version(), qmp_build_id(), tr->name, kClock, calls, warmup,
                kPrioServer, kPrioClient, static_cast<uint64_t>(n.elapsed_ns / 1000000ULL),
                n.lat.front(), pct(500), pct(900), pct(990), pct(999), n.lat.back(), mean, stddev,
                over, cps, static_cast<uint64_t>(n.cpu_ns / static_cast<uint64_t>(calls)));
}

// One measurement: a fresh server (C or C++), a fresh client of the same kind.
bool measure(bool cpp, const qmp_transport_t *tr, long calls, long warmup, Numbers &n) {
    qmp::ServerConfig cfg{};
    cfg.transport = tr;
    cfg.nthreads = 1;
    cfg.workbuf = g_workbuf;
    cfg.workbuf_size = sizeof(g_workbuf);
    qmp::Server server;
    CppEcho cpp_impl;
    bench_echo_v1_Echo_ops c_ops{};
    c_ops.Echo16 = c_echo16;
    const uint16_t instance = cpp ? 2 : 1;
    if (!server.init(cfg) || !(cpp ? cpp_impl.registerOn(server, instance)
                                   : qmp::Status::errno_(bench_echo_v1_Echo_register(
                                         server.raw(), instance, &c_ops, nullptr)))) {
        std::fprintf(stderr, "bench: server setup failed\n");
        return false;
    }
    std::atomic<int> prio_ok{-1};
    std::thread srv([&] {
        prio_ok = set_self_priority(kPrioServer) ? 1 : 0;
        (void)server.run();
    });

    qmp::ClientConfig ccfg;
    ccfg.transport = tr;
    ccfg.default_timeout = std::chrono::seconds(30);
    echo::EchoProxy proxy; // the C run uses its qmp_client_t through raw()
    qmp::Status st = qmp::Status::errno_(ENOENT);
    for (int tries = 0; tries < 200 && !st; tries++) {
        st = proxy.connect(instance, ccfg);
        if (!st) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    while (prio_ok == -1) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    bool ok = static_cast<bool>(st) && prio_ok == 1 && set_self_priority(kPrioClient);
    if (!ok) {
        std::fprintf(stderr, "bench: connect or priority setup failed\n");
    }

    echo::Blob16 in{};
    in.data.len = sizeof(in.data.data);
    for (size_t i = 0; i < sizeof(in.data.data); i++) {
        in.data.data[i] = static_cast<uint8_t>(i * 31U + 7U);
    }
    uint64_t t_begin = 0;
    uint64_t cpu_begin = 0;
    for (long i = -warmup; ok && i < calls; i++) {
        if (i == 0) {
            t_begin = mono_ns();
            cpu_begin = cpu_ns();
        }
        bool good;
        uint64_t dt;
        if (cpp) {
            const uint64_t t0 = stamp();
            const auto reply = proxy.Echo16(in);
            dt = stamp() - t0;
            good = reply.is_ok() && std::memcmp(&reply.value, &in, sizeof(in)) == 0;
        } else {
            echo::Blob16 out{};
            int32_t status = 0;
            const uint64_t t0 = stamp();
            const int rc = bench_echo_v1_Echo_Echo16(proxy.raw(), &in, &out, &status);
            dt = stamp() - t0;
            good = rc == 0 && status == 0 && std::memcmp(&out, &in, sizeof(in)) == 0;
        }
        if (!good) {
            std::fprintf(stderr, "bench: call %ld failed\n", i);
            ok = false;
        } else if (i >= 0) {
            n.lat[static_cast<size_t>(i)] = stamp_to_ns(dt);
        }
    }
    n.cpu_ns = cpu_ns() - cpu_begin;
    n.elapsed_ns = mono_ns() - t_begin;
    (void)set_self_priority(kPrioServer); // do not outrank the server while shutting down
    (void)proxy.close();
    (void)server.stop();
    srv.join();
    return ok;
}

} // namespace

int main(int argc, char **argv) {
    const char *tr_name = nullptr;
    long calls = 100000;
    long warmup = 1000;
    bool csv = false;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (std::strcmp(a, "--csv") == 0) {
            csv = true;
        } else if (std::strcmp(a, "--no-rt") == 0) {
            g_no_rt = true;
        } else if (i + 1 < argc && std::strcmp(a, "--transport") == 0) {
            tr_name = argv[++i];
        } else if (i + 1 < argc && std::strcmp(a, "--calls") == 0) {
            calls = std::atol(argv[++i]);
        } else if (i + 1 < argc && std::strcmp(a, "--warmup") == 0) {
            warmup = std::atol(argv[++i]);
        } else {
            std::fprintf(stderr,
                         "usage: %s [--transport qnx|uds] [--calls N] [--warmup N] [--csv] "
                         "[--no-rt]\n",
                         argv[0]);
            return 2;
        }
    }
    const qmp_transport_t *tr =
        tr_name != nullptr ? qmp_transport_by_name(tr_name) : qmp_transport_default();
    if (tr == nullptr || std::strcmp(tr->name, "fake") == 0 || calls < 1 || calls > 2000000 ||
        warmup < 0 || warmup > 2000000) {
        std::fprintf(stderr, "bench: bad transport or counts\n");
        return 2;
    }
#ifdef __QNXNTO__
    g_cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
#endif
    Numbers c;
    Numbers cpp;
    c.lat.assign(static_cast<size_t>(calls), 0); // allocated and touched before any call
    cpp.lat.assign(static_cast<size_t>(calls), 0);
    if (!measure(false, tr, calls, warmup, c) || !measure(true, tr, calls, warmup, cpp)) {
        return 1;
    }
    char label[64];
    (void)std::snprintf(label, sizeof(label), "%s-rtt-16-c", tr->name);
    report(label, tr, calls, warmup, c, csv);
    (void)std::snprintf(label, sizeof(label), "%s-rtt-16-cpp", tr->name);
    report(label, tr, calls, warmup, cpp, csv);
    return 0;
}
