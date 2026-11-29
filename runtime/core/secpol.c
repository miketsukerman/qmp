/* SPDX-License-Identifier: Apache-2.0 */
/* Type-name lookup for qmp.allow_types (DESIGN §7). Kept apart from the transports: it is
 * a property of the node's security policy, not of how messages travel. */
#include <stddef.h>

#include "internal.h"

#ifdef __QNXNTO__
#include <secpol/secpol.h>
#include <stdlib.h>

/* The names are looked up in a policy FILE, which has to be the one loaded into procnto:
 * $QMP_SECPOL_FILE when set (a policy pushed with secpolpush), else the system default
 * file. VERIFY(qnx8): V-QNX-050 */
uint32_t qmp_secpol_type_id(const char *type_name) {
    if (type_name == NULL) {
        return QMP_SECPOL_NO_TYPE;
    }
    const char *path = getenv("QMP_SECPOL_FILE");
    secpol_file_t *file = NULL;
    if (path != NULL && path[0] != '\0') {
        file = secpol_open(path, 0);
        if (file == NULL) {
            return QMP_SECPOL_NO_TYPE;
        }
    }
    uint32_t id = secpol_get_type_id(file, type_name);
    if (file != NULL) {
        secpol_close(file);
    }
    return id == SECPOL_INVALID_TYPE ? QMP_SECPOL_NO_TYPE : id;
}
#else
uint32_t qmp_secpol_type_id(const char *type_name) {
    (void)type_name;
    return QMP_SECPOL_NO_TYPE;
}
#endif
