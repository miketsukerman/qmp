/* SPDX-License-Identifier: Apache-2.0 */
/*
 * A service and its client in one process over the fake transport: enough to prove that a
 * project outside the qmp tree can generate bindings and link libqmp. Runs anywhere and
 * exits 0 after one successful Ping.
 */
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "trial.qmp.h"

static int on_ping(void *ctx, qmp_req_t *req, const trial_v1_PingRequest *in,
                   trial_v1_PingReply *out, int32_t *status) {
    (void)ctx;
    (void)req;
    out->n = in->n + 1U;
    *status = 0;
    return QMP_HANDLED;
}

static void *client_thread(void *arg) {
    qmp_server_t *server = (qmp_server_t *)arg;
    qmp_client_t c;
    qmp_client_cfg_t cfg = {.transport = qmp_transport_by_name("fake")};
    trial_v1_PingRequest req = {.n = 41};
    trial_v1_PingReply rep = {.n = 0};
    int32_t status = -1;
    int rc = trial_v1_Trial_connect(&c, 0, &cfg);
    if (rc == EOK) {
        rc = trial_v1_Trial_Ping(&c, &req, &rep, &status);
    }
    (void)qmp_client_close(&c);
    (void)qmp_server_stop(server);
    printf("trial_service: qmp %s build %s: Ping(41) -> rc=%d status=%" PRId32 " n=%" PRIu32 "\n",
           qmp_build_version(), qmp_build_id(), rc, status, rep.n);
    return (void *)(intptr_t)(rc == EOK && status == 0 && rep.n == 42U ? 0 : 1);
}

static uint64_t g_workbuf[QMP_SERVER_WORKBUF_SIZE(TRIAL_V1_TRIAL_MAX_MSG_SIZE, 1) / 8];

int main(void) {
    static qmp_server_t server;
    trial_v1_Trial_ops ops;
    memset(&ops, 0, sizeof(ops));
    ops.Ping = on_ping;
    qmp_server_cfg_t cfg = {.transport = qmp_transport_by_name("fake"),
                            .nthreads = 1,
                            .workbuf = g_workbuf,
                            .workbuf_size = sizeof(g_workbuf)};
    int rc = qmp_server_init(&server, &cfg);
    if (rc == EOK) {
        rc = trial_v1_Trial_register(&server, 0, &ops, NULL);
    }
    if (rc != EOK) {
        fprintf(stderr, "trial_service: register failed: %d (%s)\n", rc, strerror(rc));
        return 1;
    }
    pthread_t th;
    if (pthread_create(&th, NULL, client_thread, &server) != 0) {
        return 1;
    }
    (void)qmp_server_run(&server);
    void *ret = NULL;
    (void)pthread_join(th, &ret);
    (void)qmp_server_close(&server);
    return (int)(intptr_t)ret;
}
