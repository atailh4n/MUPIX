// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/init/policy.h - init service and device policy (Auth-A A10).
 *
 * Declarative boot policy, packed into the initrd:
 *
 *   /etc/mupix/services.policy   one service per line
 *     service=<name> path=<exec-path> uid=<n> gid=<n> groups=<n,n>
 *     caps=<NAME,NAME> inherit=<NAME,NAME> endpoint_mode=<octal>
 *
 *   /etc/mupix/devices.policy    one rule per line
 *     match=<node|class|*> owner=<uid> group=<gid> mode=<octal>
 *
 * Capability names are the CAP_ names without the prefix
 * (DAC_OVERRIDE, SETUID, ...); "none" or an empty list is the empty set.
 * A service without an inherit list inherits exactly its caps.  Lines
 * starting with '#' and blank lines are ignored.
 *
 * The parser is pure (no syscalls), so the host suite exercises it
 * directly and init only applies the result.
 */
#ifndef MUPIX_INIT_POLICY_H
#define MUPIX_INIT_POLICY_H

#include <stddef.h>
#include <stdint.h>

#include <cred.h>

#define POLICY_MAX_SERVICES 32
#define POLICY_MAX_DEVICES  16
#define POLICY_NAME_MAX     32
#define POLICY_PATH_MAX     64
#define POLICY_MATCH_MAX    40

/*
 * Largest policy text init reads.  The host suite parses the shipped
 * policy files under profiles/ with the same bound, so a file that
 * outgrows the boot buffer fails a test instead of being silently
 * truncated at boot.
 */
#define POLICY_TEXT_MAX 16384

typedef struct service_policy
{
    char name[POLICY_NAME_MAX];
    char path[POLICY_PATH_MAX];
    uid_t uid;
    gid_t gid;
    uint32_t ngroups;
    gid_t groups[NGROUPS_MAX];
    cap_t caps;
    cap_t inherit;
    uint32_t endpoint_mode;
} service_policy_t;

typedef struct device_policy
{
    char match[POLICY_MATCH_MAX];
    uid_t uid;
    gid_t gid;
    uint16_t mode;
} device_policy_t;

typedef struct policy_table
{
    service_policy_t services[POLICY_MAX_SERVICES];
    uint32_t service_count;
    device_policy_t devices[POLICY_MAX_DEVICES];
    uint32_t device_count;
} policy_table_t;

/* One capability by name (without "CAP_"), 0 for "none"/"" and (cap_t)-1
 * for an unknown name. */
cap_t policy_cap_from_name(const char *name);

/*
 * Is (uid, mode) an acceptable policy-file descriptor?  The policy files
 * are root-owned and carry no write bit, so a service cannot rewrite the
 * policy that governs it.  init performs the stat and tightens the mode;
 * this predicate is pure so the host suite can exercise it.
 */
int policy_meta_trusted(uid_t uid, uint16_t mode);

/* Find a service policy by profile name, or NULL. */
const service_policy_t *policy_find_service(const policy_table_t *table,
                                            const char *name);

/* Parse the declarative text.  Returns 0 or -1 on a malformed line. */
int policy_parse_services(policy_table_t *table, const char *text, size_t len);
int policy_parse_devices(policy_table_t *table, const char *text, size_t len);

#endif /* MUPIX_INIT_POLICY_H */
