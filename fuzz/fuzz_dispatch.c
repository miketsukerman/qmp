/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Fuzz target: the server side of the wire. Every input is handed to
 * qmp_server_dispatch() as one received message for a registered Kitchen service (nested
 * messages, strings, bytes, repeated fields, two topics), exactly as a worker would after
 * MsgReceive: header validation, control opcodes (HELLO, SUBSCRIBE, UNSUBSCRIBE, PULL,
 * REFLECT, STATS), method lookup, generated payload validators and the handlers.
 *
 * The first three input bytes steer what the transport would report about the message
 * (reply capacity, a truncated receive); the rest is the message. Replies go to a fake
 * endpoint with no such caller and are dropped. ASan and UBSan do the judging; the Echo
 * handler reads every byte of its request so that an unchecked length would be seen.
 *
 * QMP_FUZZ_WRITE_SEEDS=<dir> writes one valid message per method and control opcode into
 * <dir> at start-up (scripts/fuzz.sh uses this to seed the corpus).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/internal.h"
#include "kitchen.qmp.h"

#define MSG_CAP (QMP_TEST_KITCHEN_V1_KITCHEN_MAX_MSG_SIZE + 64U)

static qmp_server_t g_server;
static uint64_t
    g_workbuf[QMP_SERVER_WORKBUF_SIZE(QMP_TEST_KITCHEN_V1_KITCHEN_MAX_MSG_SIZE, 1) / 8 + 1];
static uint64_t g_topicbuf[QMP_TEST_KITCHEN_V1_KITCHEN_TOPIC_STORAGE_SIZE / 8 + 1];
static uint64_t g_rcv[MSG_CAP / 8 + 1];
static uint64_t g_rep[MSG_CAP / 8 + 1];
static volatile uint32_t g_sink;

static int on_echo(void *ctx, qmp_req_t *req, const qmp_test_kitchen_v1_Sink *in,
                   qmp_test_kitchen_v1_Sink *out, int32_t *status) {
    (void)ctx;
    (void)req;
    /* The validator has run: every length and count is in range, so reading the fields up
     * to their stated lengths must stay inside the struct. */
    const unsigned char *p = (const unsigned char *)in;
    uint32_t sum = 0;
    for (size_t i = 0; i < sizeof(*in); i++) {
        sum += p[i];
    }
    g_sink = sum;
    memcpy(out, in, sizeof(*out));
    *status = 0;
    return QMP_HANDLED;
}

static int on_fail(void *ctx, qmp_req_t *req, const qmp_test_kitchen_v1_Inner *in,
                   qmp_test_kitchen_v1_Inner *out, int32_t *status) {
    (void)ctx;
    (void)req;
    if (in->a < 0) {
        return EXDEV;
    }
    *out = *in;
    *status = in->a;
    return QMP_HANDLED;
}

static int on_ping(void *ctx, qmp_req_t *req, int32_t *status) {
    (void)ctx;
    (void)req;
    *status = 0;
    return QMP_HANDLED;
}

static int on_fire(void *ctx, const qmp_req_info_t *info, const qmp_test_kitchen_v1_Inner *in) {
    (void)ctx;
    g_sink = (uint32_t)info->up_priority + (uint32_t)in->a;
    return QMP_HANDLED;
}

static int on_publish(void *ctx, qmp_req_t *req, const qmp_test_kitchen_v1_Inner *in,
                      int32_t *status) {
    (void)ctx;
    (void)req;
    *status = qmp_test_kitchen_v1_Kitchen_publish_Tick(&g_server, in);
    return QMP_HANDLED;
}

static void write_seed(const char *dir, const char *name, uint16_t flags, uint16_t resource,
                       const void *payload, uint32_t len) {
    char path[512];
    (void)snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "wb");
    if (f == NULL) {
        return;
    }
    const unsigned char steer[3] = {0xFF, 0xFF, 0x00};
    qmp_hdr_t h;
    qmp_hdr_init(&h, QMP_TEST_KITCHEN_V1_KITCHEN_SERVICE_ID, 0, resource,
                 QMP_TEST_KITCHEN_V1_KITCHEN_VER_MAJOR, QMP_TEST_KITCHEN_V1_KITCHEN_VER_MINOR,
                 flags, len);
    (void)fwrite(steer, 1, sizeof(steer), f);
    (void)fwrite(&h, 1, sizeof(h), f);
    if (len > 0) {
        (void)fwrite(payload, 1, len, f);
    }
    (void)fclose(f);
}

static void write_seeds(const char *dir) {
    static qmp_test_kitchen_v1_Sink sink;
    qmp_test_kitchen_v1_Inner inner;
    memset(&inner, 0, sizeof(inner));
    inner.a = 1;
    qmp_subscribe_t sub;
    memset(&sub, 0, sizeof(sub));
    sub.topic_id = QMP_TEST_KITCHEN_V1_KITCHEN_T_TICK;
    qmp_pull_t pull;
    memset(&pull, 0, sizeof(pull));
    pull.topic_id = QMP_TEST_KITCHEN_V1_KITCHEN_T_LOG;
    qmp_unsubscribe_t unsub;
    memset(&unsub, 0, sizeof(unsub));
    qmp_reflect_t refl = {0, 64};
    write_seed(dir, "echo", 0, QMP_TEST_KITCHEN_V1_KITCHEN_M_ECHO, &sink, sizeof(sink));
    write_seed(dir, "fail", 0, QMP_TEST_KITCHEN_V1_KITCHEN_M_FAIL, &inner, sizeof(inner));
    write_seed(dir, "ping", 0, QMP_TEST_KITCHEN_V1_KITCHEN_M_PING, NULL, 0);
    write_seed(dir, "fire", QMP_F_ONEWAY, QMP_TEST_KITCHEN_V1_KITCHEN_M_FIRE, &inner,
               sizeof(inner));
    write_seed(dir, "publish", 0, QMP_TEST_KITCHEN_V1_KITCHEN_M_PUBLISH, &inner, sizeof(inner));
    write_seed(dir, "hello", QMP_F_CONTROL, QMP_OP_HELLO, NULL, 0);
    write_seed(dir, "subscribe", QMP_F_CONTROL, QMP_OP_SUBSCRIBE, &sub, sizeof(sub));
    write_seed(dir, "unsubscribe", QMP_F_CONTROL, QMP_OP_UNSUBSCRIBE, &unsub, sizeof(unsub));
    write_seed(dir, "pull", QMP_F_CONTROL, QMP_OP_PULL, &pull, sizeof(pull));
    write_seed(dir, "reflect", QMP_F_CONTROL, QMP_OP_REFLECT, &refl, sizeof(refl));
    write_seed(dir, "stats", QMP_F_CONTROL, QMP_OP_STATS, NULL, 0);
}

int LLVMFuzzerInitialize(int *argc, char ***argv) {
    (void)argc;
    (void)argv;
    static qmp_test_kitchen_v1_Kitchen_ops ops;
    ops.Echo = on_echo;
    ops.Fail = on_fail;
    ops.Ping = on_ping;
    ops.Fire = on_fire;
    ops.Publish = on_publish;
    qmp_server_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.transport = qmp_transport_fake();
    cfg.nthreads = 1;
    cfg.workbuf = g_workbuf;
    cfg.workbuf_size = sizeof(g_workbuf);
    cfg.topicbuf = g_topicbuf;
    cfg.topicbuf_size = sizeof(g_topicbuf);
    if (qmp_server_init(&g_server, &cfg) != EOK ||
        qmp_test_kitchen_v1_Kitchen_register(&g_server, 0, &ops, NULL) != EOK) {
        abort();
    }
    const char *seeds = getenv("QMP_FUZZ_WRITE_SEEDS");
    if (seeds != NULL && seeds[0] != '\0') {
        write_seeds(seeds);
    }
    return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 3) {
        return 0;
    }
    const uint32_t dst = (uint32_t)data[0] | ((uint32_t)data[1] << 8);
    const unsigned truncated = data[2] & 1U;
    data += 3;
    size -= 3;
    size_t len = size < MSG_CAP ? size : MSG_CAP;
    memset(g_rcv, 0, sizeof(g_rcv));
    memcpy(g_rcv, data, len);

    qmp_rcv_info_t info;
    memset(&info, 0, sizeof(info));
    /* Slot 0 with a generation no caller ever had: the fake answers ESRCH ("that caller is
     * gone"), which the runtime drops without logging. */
    info.rcvid = (int64_t)0x7FFF0000;
    info.scoid = 1;
    info.pid = 4242;
    info.priority = 10;
    info.msglen = (uint32_t)len;
    info.srcmsglen = (uint32_t)(truncated ? size + 100U : size);
    info.dstmsglen = dst == 0xFFFFU ? 0U : dst; /* 0 = unknown, as on a non-QNX transport */
    info.kind = QMP_RCV_MESSAGE;
    info.cred_valid = 1;
    qmp_server_dispatch((qmp_server_impl_t *)(void *)&g_server, &info, (uint8_t *)g_rcv, len,
                        (uint8_t *)g_rep, sizeof(g_rep), NULL);
    return 0;
}
