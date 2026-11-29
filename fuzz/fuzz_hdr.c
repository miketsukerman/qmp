/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Fuzz target: the header checks both sides apply to untrusted bytes. The input is a
 * request header, a reply header and three lengths; qmp_hdr_validate() and
 * qmp_hdr_validate_reply() must classify them without reading outside the two structs, and
 * a reply they accept must fit the buffer the client offered.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <qmp/qmp.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    qmp_hdr_t req;
    qmp_hdr_t rep;
    uint32_t lens[3];
    if (size < sizeof(req) + sizeof(rep) + sizeof(lens)) {
        return 0;
    }
    memcpy(&req, data, sizeof(req));
    memcpy(&rep, data + sizeof(req), sizeof(rep));
    memcpy(lens, data + sizeof(req) + sizeof(rep), sizeof(lens));
    const size_t total = lens[0] % (2U * QMP_MAX_PAYLOAD);
    const size_t reply_total = lens[1] % (2U * QMP_MAX_PAYLOAD);
    const size_t cap = lens[2] % (2U * QMP_MAX_PAYLOAD);

    if (qmp_hdr_validate(&req, total) == EOK) {
        /* An accepted request states exactly the bytes that arrived. */
        if (req.type != QMP_MSG_TYPE || total != QMP_HDR_SIZE + (size_t)req.payload_len ||
            (req.flags & QMP_F_IS_REPLY) != 0) {
            abort();
        }
    }
    if (qmp_hdr_validate_reply(&rep, &req, reply_total, cap) == EOK) {
        /* An accepted reply answers this request and its payload fits the caller's buffer. */
        if ((rep.flags & QMP_F_IS_REPLY) == 0 || rep.resource_id != req.resource_id ||
            (size_t)rep.payload_len > cap) {
            abort();
        }
    }
    return 0;
}
