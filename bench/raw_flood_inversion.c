/* SPDX-License-Identifier: Apache-2.0 */
/*
 * A consequence of V-QNX-010 with raw kernel calls only (no libqmp): a priority-30 caller of a
 * server that also serves priority-8 flood clients, with a priority-15 CPU hog, all on one
 * CPU. Most calls take microseconds thanks to priority inheritance; a few wait for a whole
 * hog burst. bench/latency.c shows the same through libqmp (--flood K --hog-burst-ms 20).
 *
 * Usage: on -C 3 qmp_bench_raw_flood_inversion [FLOOD [SERVER_PRIO [CALLS]]]
 *   FLOOD        number of flood clients (default 4; 0 shows the hog alone is harmless)
 *   SERVER_PRIO  the server thread's own priority (default 10; the hog runs at 15)
 *   CALLS        measured calls at about 1 kHz (default 20000)
 * Output: one line with the number of calls that took over 1 ms and the longest call.
 */
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include <time.h>

static int g_chid;
static int g_server_prio = 10;
static atomic_int g_stop;

static void set_prio(int p) {
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = p;
    (void)pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
}

static uint64_t now_ns(void) {
    struct timespec t;
    (void)clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}

static void *server(void *arg) {
    (void)arg;
    char buf[64];
    set_prio(g_server_prio);
    for (;;) {
        rcvid_t rcvid = MsgReceive(g_chid, buf, sizeof(buf), NULL);
        if (rcvid <= 0) {
            continue;
        }
        (void)MsgReply(rcvid, 0, buf, 16);
    }
    return NULL;
}

static void *flood(void *arg) {
    (void)arg;
    char buf[64] = {0};
    int coid = ConnectAttach(0, 0, g_chid, _NTO_SIDE_CHANNEL, 0);
    set_prio(8);
    while (!atomic_load(&g_stop)) {
        (void)MsgSend(coid, buf, 40, buf, 40);
    }
    return NULL;
}

static void *hog(void *arg) {
    (void)arg;
    volatile unsigned sink = 0;
    set_prio(15);
    while (!atomic_load(&g_stop)) {
        uint64_t end = now_ns() + 20000000ULL;
        while (now_ns() < end) {
            for (unsigned i = 0; i < 1000; i++) {
                sink += i;
            }
        }
        struct timespec idle = {0, 5000000};
        (void)nanosleep(&idle, NULL);
    }
    return NULL;
}

int main(int argc, char **argv) {
    int nflood = argc > 1 ? atoi(argv[1]) : 4;
    g_server_prio = argc > 2 ? atoi(argv[2]) : 10;
    long calls = argc > 3 ? atol(argv[3]) : 20000;
    if (nflood < 0 || nflood > 16 || g_server_prio < 1 || g_server_prio > 255 || calls < 1) {
        fprintf(stderr, "usage: %s [FLOOD [SERVER_PRIO [CALLS]]]\n", argv[0]);
        return 2;
    }
    g_chid = ChannelCreate(0);
    pthread_t tid;
    (void)pthread_create(&tid, NULL, server, NULL);
    for (int i = 0; i < nflood; i++) {
        (void)pthread_create(&tid, NULL, flood, NULL);
    }
    (void)pthread_create(&tid, NULL, hog, NULL);
    int coid = ConnectAttach(0, 0, g_chid, _NTO_SIDE_CHANNEL, 0);
    set_prio(30);
    char buf[64] = {0};
    const uint64_t cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    uint32_t rng = 0x9E3779B9U;
    uint64_t next = now_ns();
    uint64_t max_ns = 0;
    long over = 0;
    for (long i = 0; i < calls; i++) {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        next += 500000U + rng % 1000000U; /* 0.5 .. 1.5 ms */
        struct timespec ts = {(time_t)(next / 1000000000ULL), (long)(next % 1000000000ULL)};
        (void)clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
        uint64_t c0 = ClockCycles();
        (void)MsgSend(coid, buf, 40, buf, 40);
        uint64_t ns = (ClockCycles() - c0) * 1000000000ULL / cps;
        over += ns > 1000000ULL;
        if (ns > max_ns) {
            max_ns = ns;
        }
        if (now_ns() > next) {
            next = now_ns();
        }
    }
    atomic_store(&g_stop, 1);
    printf("flood=%d server_prio=%d calls=%ld over_1ms=%ld max_ns=%llu\n", nflood, g_server_prio,
           calls, over, (unsigned long long)max_ns);
    return 0;
}
