// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <mupix_ids.h>

#include <string.h>

/*
 * Symbolic identity names (libc/include/mupix_ids.h).
 *
 * Only the names a policy file or a mount option may spell are listed.
 * The numeric values live in the header, so there is exactly one table to
 * change when an identity moves.
 */
typedef struct id_name
{
    const char *name;
    uint32_t id;
} id_name_t;

static const id_name_t uid_names[] = {
    { "shell", MUPIX_UID_SHELL },
    { "logd", MUPIX_UID_LOGD },
    { "console", MUPIX_UID_CONSOLE },
    { "block", MUPIX_UID_BLOCK },
    { "fs", MUPIX_UID_FS },
    { "net", MUPIX_UID_NET },
    { "proc", MUPIX_UID_PROC },
    { "drvmgr", MUPIX_UID_DRVMGR },
    { "display", MUPIX_UID_DISPLAY },
    { "term", MUPIX_UID_TERM },
    { "driver", MUPIX_UID_DRIVER },
    { "policytest", MUPIX_UID_POLICYTEST },
};

/*
 * Class groups and the service private groups.  A class name is bare
 * ("net"); a service group carries the "svc-" prefix so "net" can never
 * mean netsrv's own group.
 */
static const id_name_t gid_names[] = {
    { "disk", MUPIX_GID_DISK },
    { "net", MUPIX_GID_NET },
    { "input", MUPIX_GID_INPUT },
    { "tty", MUPIX_GID_TTY },
    { "display", MUPIX_GID_DISPLAY },
    { "audio", MUPIX_GID_AUDIO },
    { "usb", MUPIX_GID_USB },
    { "svc-shell", MUPIX_GID_SVC_SHELL },
    { "svc-logd", MUPIX_GID_SVC_LOGD },
    { "svc-console", MUPIX_GID_SVC_CONSOLE },
    { "svc-block", MUPIX_GID_SVC_BLOCK },
    { "svc-fs", MUPIX_GID_SVC_FS },
    { "svc-net", MUPIX_GID_SVC_NET },
    { "svc-proc", MUPIX_GID_SVC_PROC },
    { "svc-drvmgr", MUPIX_GID_SVC_DRVMGR },
    { "svc-display", MUPIX_GID_SVC_DISPLAY },
    { "svc-term", MUPIX_GID_SVC_TERM },
    { "svc-driver", MUPIX_GID_SVC_DRIVER },
    { "svc-policytest", MUPIX_GID_SVC_POLICYTEST },
};

static uint32_t lookup(const id_name_t *table, size_t count, const char *name)
{
    if (!name)
        return MUPIX_ID_NONE;

    for (size_t i = 0; i < count; i++)
        if (strcmp(table[i].name, name) == 0)
            return table[i].id;
    return MUPIX_ID_NONE;
}

uint32_t mupix_uid_from_name(const char *name)
{
    return lookup(uid_names, sizeof(uid_names) / sizeof(uid_names[0]), name);
}

uint32_t mupix_gid_from_name(const char *name)
{
    return lookup(gid_names, sizeof(gid_names) / sizeof(gid_names[0]), name);
}
