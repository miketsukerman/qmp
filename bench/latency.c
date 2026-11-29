/* SPDX-License-Identifier: Apache-2.0 */
/*
 * W4 latency benchmark: round-trip time of one echo call at four payload sizes, over the
 * transport chosen with --transport, with optional load.
 *
 *   server  priority 10   libqmp workers (--server-threads, default 1) serving
 *                         bench.echo.v1.Echo (the handler copies in to out)
 *   flood   priority 8    K threads, each with its own connection, calling Echo16 back to back
 *   hog     priority 15   spins BURST ms, sleeps IDLE ms, repeats
 *   client  priority 30   the measured caller (this is main)
 *
 * All are threads of this process. Start it pinned to ONE cpu (`on -C <cpu>` on QNX,
 * bench/run-latency.sh does that): the numbers are then the cost of the synchronous hand-off
 * client -> server -> client with nothing running in parallel, and flood and hog compete with
 * the server for that cpu.
 *
 * Modes, by --period-us:
 *   0     back to back: round-trip percentiles, throughput (calls/s) and CPU time per call
 *         (process CPU time, i.e. client stub + kernel + server handler together;
 *         reported as 0 when flood or hog threads run)
 *   > 0   periodic, jittered by +-50 % from a fixed seed: latency distribution and its
 *         spread (stddev, p99.9 - p50) under whatever load is configured
 *
 * Time base: ClockCycles() scaled by SYSPAGE cycles_per_sec on QNX, CLOCK_MONOTONIC elsewhere.
 *
 * Usage: qmp_bench_latency [--transport qnx|uds] [--size 16|1024|16384|65536] [--calls N]
 *            [--warmup N] [--period-us US] [--flood K] [--hog-burst-ms MS] [--hog-idle-ms MS]
 *            [--server-threads N] [--fixed-priority] [--prio-server P] [--prio-flood P] [--prio-hog
 * P]
 *            [--prio-client P] [--label TEXT] [--dump FILE] [--csv] [--csv-header] [--no-rt]
 *   --csv          print one CSV row instead of the "result:" line
 *   --csv-header   print the CSV column names and exit
 *   --dump FILE    write every measured latency in nanoseconds, one per line, call order
 *   --no-rt        do not change thread priorities (functional check on a host)
 *
 * Exit code 0 when every measured call succeeded and echoed its payload, 1 otherwise, 2 on
 * usage errors.
 */
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef __QNXNTO__
#include <sys/neutrino.h>
#include <sys/syspage.h>
#endif

#include "echo.qmp.h"

#define MAX_CALLS          2000000L
#define MAX_FLOOD          16
#define MAX_SERVER_THREADS 4

/* ---- time ------------------------------------------------------------------------------ */

static uint64_t mono_ns(void) {
    struct timespec ts;
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

#ifdef __QNXNTO__
static uint64_t g_cps; /* cycles per second */
static const char *const k_clock = "ClockCycles";
static uint64_t stamp(void) {
    return ClockCycles();
}
static uint64_t stamp_to_ns(uint64_t cycles) {
    /* Split so the multiplication cannot overflow for intervals of any realistic length. */
    return (cycles / g_cps) * 1000000000ULL + ((cycles % g_cps) * 1000000000ULL) / g_cps;
}
#else
static const char *const k_clock = "clock_gettime";
static uint64_t stamp(void) {
    return mono_ns();
}
static uint64_t stamp_to_ns(uint64_t ns) {
    return ns;
}
#endif

static uint64_t cpu_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void sleep_until(uint64_t t_ns) {
    struct timespec ts = {(time_t)(t_ns / 1000000000ULL), (long)(t_ns % 1000000000ULL)};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {
    }
}

/* ---- priorities ------------------------------------------------------------------------ */

static int g_no_rt;

static int set_self_priority(int prio) {
    if (g_no_rt) {
        return 0;
    }
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = prio;
    return pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
}

/* ---- server ---------------------------------------------------------------------------- */

typedef struct srv_ctx {
    qmp_server_t server;
    int prio;
    atomic_int prio_rc; /* -1 until the thread has tried to set its priority */
} srv_ctx_t;

#define ECHO_HANDLER(NAME, TYPE)                                                                   \
    static int on_##NAME(void *ctx, qmp_req_t *req, const TYPE *in, TYPE *out, int32_t *status) {  \
        (void)ctx;                                                                                 \
        (void)req;                                                                                 \
        memcpy(out, in, sizeof(*out));                                                             \
        *status = 0;                                                                               \
        return QMP_HANDLED;                                                                        \
    }
ECHO_HANDLER(echo16, bench_echo_v1_Blob16)
ECHO_HANDLER(echo1k, bench_echo_v1_Blob1K)
ECHO_HANDLER(echo16k, bench_echo_v1_Blob16K)
ECHO_HANDLER(echo64k, bench_echo_v1_Blob64K)

static void *server_thread(void *arg) {
    srv_ctx_t *sc = (srv_ctx_t *)arg;
    atomic_store(&sc->prio_rc, set_self_priority(sc->prio));
    (void)qmp_server_run(&sc->server);
    return NULL;
}

/* ---- load ------------------------------------------------------------------------------ */

typedef struct load_ctx {
    const qmp_transport_t *tr;
    int prio;
    atomic_int prio_rc;
    uint32_t burst_ms;
    uint32_t idle_ms;
    atomic_uint_fast64_t count; /* flood: calls made; hog: bursts finished */
    atomic_int failed;
} load_ctx_t;

static atomic_int g_stop;

static void *hog_thread(void *arg) {
    load_ctx_t *lc = (load_ctx_t *)arg;
    atomic_store(&lc->prio_rc, set_self_priority(lc->prio));
    volatile uint32_t sink = 0;
    while (!atomic_load(&g_stop)) {
        uint64_t end = mono_ns() + (uint64_t)lc->burst_ms * 1000000ULL;
        while (mono_ns() < end && !atomic_load(&g_stop)) {
            for (int i = 0; i < 1000; i++) {
                sink += (uint32_t)i;
            }
        }
        atomic_fetch_add(&lc->count, 1);
        sleep_until(mono_ns() + (uint64_t)lc->idle_ms * 1000000ULL);
    }
    return NULL;
}

static void *flood_thread(void *arg) {
    load_ctx_t *lc = (load_ctx_t *)arg;
    qmp_client_t c;
    qmp_client_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.transport = lc->tr;
    cfg.default_timeout_ns = 30ULL * 1000000000ULL;
    int rc = bench_echo_v1_Echo_connect(&c, 0, &cfg);
    if (rc != EOK) {
        atomic_store(&lc->failed, 1);
        atomic_store(&lc->prio_rc, rc);
        return NULL;
    }
    atomic_store(&lc->prio_rc, set_self_priority(lc->prio));
    bench_echo_v1_Blob16 in;
    bench_echo_v1_Blob16 out;
    memset(&in, 0, sizeof(in));
    in.data.len = (uint16_t)sizeof(in.data.data);
    int32_t status = 0;
    while (!atomic_load(&g_stop)) {
        rc = bench_echo_v1_Echo_Echo16(&c, &in, &out, &status);
        if (rc != EOK || status != 0) {
            atomic_store(&lc->failed, 1);
            break;
        }
        atomic_fetch_add(&lc->count, 1);
    }
    (void)qmp_client_close(&c);
    return NULL;
}

/* ---- measured call --------------------------------------------------------------------- */

static bench_echo_v1_Blob64K g_in;  /* large enough for every size; the smaller types are */
static bench_echo_v1_Blob64K g_out; /* prefixes of it in layout (len, then data)          */

static int call_once(qmp_client_t *c, long size, int32_t *status) {
    switch (size) {
    case 16:
        return bench_echo_v1_Echo_Echo16(c, (const bench_echo_v1_Blob16 *)(const void *)&g_in,
                                         (bench_echo_v1_Blob16 *)(void *)&g_out, status);
    case 1024:
        return bench_echo_v1_Echo_Echo1K(c, (const bench_echo_v1_Blob1K *)(const void *)&g_in,
                                         (bench_echo_v1_Blob1K *)(void *)&g_out, status);
    case 16384:
        return bench_echo_v1_Echo_Echo16K(c, (const bench_echo_v1_Blob16K *)(const void *)&g_in,
                                          (bench_echo_v1_Blob16K *)(void *)&g_out, status);
    default:
        return bench_echo_v1_Echo_Echo64K(c, &g_in, &g_out, status);
    }
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a;
    uint64_t y = *(const uint64_t *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

/* Nearest-rank percentile of a sorted array. */
static uint64_t pct(const uint64_t *sorted, long n, unsigned permille) {
    size_t idx = ((size_t)n * permille + 999U) / 1000U;
    return sorted[idx == 0 ? 0 : idx - 1];
}

static uint64_t
    g_workbuf[QMP_SERVER_WORKBUF_SIZE(BENCH_ECHO_V1_ECHO_MAX_MSG_SIZE, MAX_SERVER_THREADS) / 8 + 1];

#define CSV_HEADER                                                                                 \
    "label,version,build,transport,clock,size_bytes,calls,warmup,period_us,flood,hog_burst_ms,"    \
    "hog_idle_ms,fixed_priority,server_threads,prio_server,prio_flood,prio_hog,prio_client,"       \
    "elapsed_ms,"                                                                                  \
    "min_ns,p50_ns,p90_ns,p99_ns,p999_ns,max_ns,mean_ns,stddev_ns,over_1ms,calls_per_s,"           \
    "cpu_ns_per_call,flood_calls,hog_bursts"

static int usage(const char *argv0) {
    fprintf(stderr,
            "usage: %s [--transport qnx|uds] [--size 16|1024|16384|65536] [--calls N]\n"
            "          [--warmup N] [--period-us US] [--flood K] [--hog-burst-ms MS]\n"
            "          [--hog-idle-ms MS] [--server-threads N] [--fixed-priority] [--prio-server "
            "P] [--prio-flood P]\n"
            "          [--prio-hog P] [--prio-client P] [--label TEXT] [--dump FILE] [--csv]\n"
            "          [--csv-header] [--no-rt]\n",
            argv0);
    return 2;
}

int main(int argc, char **argv) {
    const char *tr_name = NULL;
    const char *label = NULL;
    const char *dump = NULL;
    int fixed_priority = 0;
    int csv = 0;
    long size = 16;
    long calls = 100000;
    long warmup = 1000;
    long period_us = 0;
    long flood = 0;
    long server_threads = 1;
    long burst_ms = 0;
    long idle_ms = 5;
    long prio_server = 10;
    long prio_flood = 8;
    long prio_hog = 15;
    long prio_client = 30;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (strcmp(a, "--fixed-priority") == 0) {
            fixed_priority = 1;
            continue;
        }
        if (strcmp(a, "--no-rt") == 0) {
            g_no_rt = 1;
            continue;
        }
        if (strcmp(a, "--csv") == 0) {
            csv = 1;
            continue;
        }
        if (strcmp(a, "--csv-header") == 0) {
            puts(CSV_HEADER);
            return 0;
        }
        if (v == NULL) {
            return usage(argv[0]);
        }
        i++;
        if (strcmp(a, "--transport") == 0) {
            tr_name = v;
        } else if (strcmp(a, "--label") == 0) {
            label = v;
        } else if (strcmp(a, "--dump") == 0) {
            dump = v;
        } else if (strcmp(a, "--size") == 0) {
            size = atol(v);
        } else if (strcmp(a, "--calls") == 0) {
            calls = atol(v);
        } else if (strcmp(a, "--warmup") == 0) {
            warmup = atol(v);
        } else if (strcmp(a, "--period-us") == 0) {
            period_us = atol(v);
        } else if (strcmp(a, "--flood") == 0) {
            flood = atol(v);
        } else if (strcmp(a, "--server-threads") == 0) {
            server_threads = atol(v);
        } else if (strcmp(a, "--hog-burst-ms") == 0) {
            burst_ms = atol(v);
        } else if (strcmp(a, "--hog-idle-ms") == 0) {
            idle_ms = atol(v);
        } else if (strcmp(a, "--prio-server") == 0) {
            prio_server = atol(v);
        } else if (strcmp(a, "--prio-flood") == 0) {
            prio_flood = atol(v);
        } else if (strcmp(a, "--prio-hog") == 0) {
            prio_hog = atol(v);
        } else if (strcmp(a, "--prio-client") == 0) {
            prio_client = atol(v);
        } else {
            return usage(argv[0]);
        }
    }
    if ((size != 16 && size != 1024 && size != 16384 && size != 65536) || calls < 1 ||
        calls > MAX_CALLS || warmup < 0 || warmup > MAX_CALLS || period_us < 0 ||
        period_us > 10000000 || flood < 0 || flood > MAX_FLOOD || server_threads < 1 ||
        server_threads > MAX_SERVER_THREADS || burst_ms < 0 || burst_ms > 10000 || idle_ms < 1 ||
        idle_ms > 10000 || prio_server < 1 || prio_server > 255 || prio_flood < 1 ||
        prio_flood > 255 || prio_hog < 1 || prio_hog > 255 || prio_client < 1 ||
        prio_client > 255) {
        return usage(argv[0]);
    }
    const qmp_transport_t *tr =
        tr_name != NULL ? qmp_transport_by_name(tr_name) : qmp_transport_default();
    if (tr == NULL || strcmp(tr->name, "fake") == 0) {
        fprintf(stderr, "bench: transport \"%s\" is not usable here (qnx or uds)\n",
                tr_name != NULL ? tr_name : "default");
        return 2;
    }
    if (label == NULL) {
        label = tr->name;
    }
#ifdef __QNXNTO__
    g_cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    if (g_cps == 0) {
        fprintf(stderr, "bench: cycles_per_sec is 0\n");
        return 1;
    }
#endif
    uint64_t *lat = (uint64_t *)malloc((size_t)calls * sizeof(*lat)); /* before any call */
    if (lat == NULL) {
        return 1;
    }
    memset(lat, 0, (size_t)calls * sizeof(*lat)); /* touch every page now, not while timing */

    static srv_ctx_t sc;
    sc.prio = (int)prio_server;
    atomic_init(&sc.prio_rc, -1);
    bench_echo_v1_Echo_ops ops;
    memset(&ops, 0, sizeof(ops));
    ops.Echo16 = on_echo16;
    ops.Echo1K = on_echo1k;
    ops.Echo16K = on_echo16k;
    ops.Echo64K = on_echo64k;
    qmp_server_cfg_t scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.transport = tr;
    scfg.nthreads = (int)server_threads;
    scfg.listen_flags = fixed_priority ? QMP_LISTEN_FIXED_PRIORITY : 0;
    scfg.workbuf = g_workbuf;
    scfg.workbuf_size = sizeof(g_workbuf);
    int rc = qmp_server_init(&sc.server, &scfg);
    if (rc == EOK) {
        rc = bench_echo_v1_Echo_register(&sc.server, 0, &ops, &sc);
    }
    if (rc != EOK) {
        fprintf(stderr, "bench: server setup failed: %d (%s)\n", rc, strerror(rc));
        return 1;
    }
    pthread_t srv_tid;
    if (pthread_create(&srv_tid, NULL, server_thread, &sc) != 0) {
        fprintf(stderr, "bench: cannot create the server thread\n");
        return 1;
    }

    qmp_client_t c;
    qmp_client_cfg_t ccfg;
    memset(&ccfg, 0, sizeof(ccfg));
    ccfg.transport = tr;
    ccfg.default_timeout_ns = 30ULL * 1000000000ULL;
    rc = ENOENT;
    for (int tries = 0; tries < 200 && rc != EOK; tries++) { /* the server thread is starting */
        rc = bench_echo_v1_Echo_connect(&c, 0, &ccfg);
        if (rc != EOK) {
            sleep_until(mono_ns() + 10000000ULL);
        }
    }
    if (rc != EOK) {
        fprintf(stderr, "bench: connect failed: %d (%s)\n", rc, strerror(rc));
        return 1;
    }

    static load_ctx_t hc;
    static load_ctx_t fc[MAX_FLOOD];
    pthread_t hog_tid;
    pthread_t flood_tid[MAX_FLOOD];
    int hog = burst_ms > 0;
    hc.prio = (int)prio_hog;
    hc.burst_ms = (uint32_t)burst_ms;
    hc.idle_ms = (uint32_t)idle_ms;
    atomic_init(&hc.prio_rc, -1);
    if (hog && pthread_create(&hog_tid, NULL, hog_thread, &hc) != 0) {
        fprintf(stderr, "bench: cannot create the hog thread\n");
        return 1;
    }
    for (long k = 0; k < flood; k++) {
        fc[k].tr = tr;
        fc[k].prio = (int)prio_flood;
        atomic_init(&fc[k].prio_rc, -1);
        if (pthread_create(&flood_tid[k], NULL, flood_thread, &fc[k]) != 0) {
            fprintf(stderr, "bench: cannot create a flood thread\n");
            return 1;
        }
    }
    /* Every thread reports whether it got its priority before the measurement starts. */
    int prio_bad = 0;
    for (;;) {
        int pending = atomic_load(&sc.prio_rc) == -1 || (hog && atomic_load(&hc.prio_rc) == -1);
        for (long k = 0; k < flood; k++) {
            pending = pending || atomic_load(&fc[k].prio_rc) == -1;
        }
        if (!pending) {
            break;
        }
        sleep_until(mono_ns() + 1000000ULL);
    }
    prio_bad = atomic_load(&sc.prio_rc) != 0 || (hog && atomic_load(&hc.prio_rc) != 0);
    for (long k = 0; k < flood; k++) {
        prio_bad = prio_bad || atomic_load(&fc[k].prio_rc) != 0;
    }
    if (set_self_priority((int)prio_client) != 0 || prio_bad) {
        fprintf(stderr, "bench: a thread could not connect or set its priority\n");
        return 1;
    }

    /* A recognisable payload, checked after every measured call (outside the timed part). */
    g_in.data.len = (uint16_t)(size - 2);
    for (long i = 0; i < size - 2; i++) {
        g_in.data.data[i] = (uint8_t)(i * 31 + 7);
    }
    int32_t status = 0;
    int failed = 0;
    uint64_t next = mono_ns();
    uint32_t rng = 0x9E3779B9U; /* fixed seed: every run sees the same call schedule */
    uint64_t t_begin = 0;
    uint64_t cpu_begin = 0;
    for (long i = -warmup; i < calls; i++) {
        if (i == 0) {
            t_begin = mono_ns();
            cpu_begin = cpu_ns();
        }
        if (period_us > 0) {
            /* Period jittered uniformly over [0.5, 1.5) x PERIOD (xorshift32). */
            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5;
            uint64_t period_ns = (uint64_t)period_us * 1000ULL;
            next += period_ns / 2U + (uint64_t)rng % period_ns;
            sleep_until(next);
        }
        uint64_t t0 = stamp();
        rc = call_once(&c, size, &status);
        uint64_t dt = stamp() - t0;
        if (rc != EOK || status != 0 || g_out.data.len != g_in.data.len ||
            memcmp(g_out.data.data, g_in.data.data, (size_t)(size - 2)) != 0) {
            fprintf(stderr, "bench: call %ld failed rc=%d (%s) status=%" PRId32 "\n", i, rc,
                    strerror(rc), status);
            failed = 1;
            break;
        }
        g_out.data.len = 0; /* the next reply must write it again */
        if (i >= 0) {
            lat[i] = stamp_to_ns(dt);
        }
        if (period_us > 0 && mono_ns() > next) {
            next = mono_ns(); /* a late call must not cause a burst of catch-up calls */
        }
    }
    const uint64_t cpu_total = cpu_ns() - cpu_begin;
    const uint64_t elapsed_ns = mono_ns() - t_begin;

    atomic_store(&g_stop, 1);
    uint64_t flood_calls = 0;
    for (long k = 0; k < flood; k++) {
        (void)pthread_join(flood_tid[k], NULL);
        flood_calls += (uint64_t)atomic_load(&fc[k].count);
        failed = failed || atomic_load(&fc[k].failed);
    }
    if (hog) {
        (void)pthread_join(hog_tid, NULL);
    }
    (void)qmp_client_close(&c);
    (void)qmp_server_stop(&sc.server);
    (void)pthread_join(srv_tid, NULL);
    (void)qmp_server_close(&sc.server);
    if (failed) {
        free(lat);
        return 1;
    }

    if (dump != NULL) {
        FILE *f = fopen(dump, "w");
        if (f == NULL) {
            fprintf(stderr, "bench: cannot write %s: %s\n", dump, strerror(errno));
        } else {
            for (long i = 0; i < calls; i++) {
                fprintf(f, "%" PRIu64 "\n", lat[i]);
            }
            (void)fclose(f);
        }
    }
    double sum = 0.0;
    long over_1ms = 0;
    for (long i = 0; i < calls; i++) {
        sum += (double)lat[i];
        over_1ms += lat[i] > 1000000ULL;
    }
    const double mean = sum / (double)calls;
    double var = 0.0;
    for (long i = 0; i < calls; i++) {
        const double d = (double)lat[i] - mean;
        var += d * d;
    }
    const double stddev = sqrt(var / (double)calls);
    qsort(lat, (size_t)calls, sizeof(*lat), cmp_u64);
    const double calls_per_s = elapsed_ns != 0 ? (double)calls * 1e9 / (double)elapsed_ns : 0.0;
    /* With load threads the process CPU time is mostly theirs: report 0, not a wrong number. */
    const uint64_t cpu_per_call = (flood > 0 || hog) ? 0 : cpu_total / (uint64_t)calls;
    printf(csv ? "%s,%s,%s,%s,%s,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%d,%ld,%ld,%ld,%ld,%ld,%" PRIu64
                 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
                 ",%.0f,%.0f,%ld,%.0f,%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n"
               : "result: label=%s version=%s build=%s transport=%s clock=%s size_bytes=%ld "
                 "calls=%ld warmup=%ld period_us=%ld flood=%ld hog_burst_ms=%ld hog_idle_ms=%ld "
                 "fixed_priority=%d server_threads=%ld prio_server=%ld prio_flood=%ld prio_hog=%ld "
                 "prio_client=%ld "
                 "elapsed_ms=%" PRIu64 " min_ns=%" PRIu64 " p50_ns=%" PRIu64 " p90_ns=%" PRIu64
                 " p99_ns=%" PRIu64 " p999_ns=%" PRIu64 " max_ns=%" PRIu64
                 " mean_ns=%.0f stddev_ns=%.0f over_1ms=%ld calls_per_s=%.0f "
                 "cpu_ns_per_call=%" PRIu64 " flood_calls=%" PRIu64 " hog_bursts=%" PRIu64 "\n",
           label, qmp_build_version(), qmp_build_id(), tr->name, k_clock, size, calls, warmup,
           period_us, flood, burst_ms, idle_ms, fixed_priority, server_threads, prio_server,
           prio_flood, prio_hog, prio_client, (uint64_t)(elapsed_ns / 1000000ULL), lat[0],
           pct(lat, calls, 500), pct(lat, calls, 900), pct(lat, calls, 990), pct(lat, calls, 999),
           lat[calls - 1], mean, stddev, over_1ms, calls_per_s, cpu_per_call, flood_calls,
           (uint64_t)atomic_load(&hc.count));
    free(lat);
    return 0;
}
