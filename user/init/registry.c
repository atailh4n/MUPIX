// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include "registry.h"
#include <errno.h>
#include <string.h>
#include <unistd.h>

static void drop(registry_t *r, registration_t *entry)
{
    if (entry->dynamic)
        r->release(entry->fd);
    memset(entry, 0, sizeof(*entry));
}

void registry_sweep(registry_t *r)
{
    for (unsigned i = 0; i < sizeof(r->entries) / sizeof(*r->entries); i++)
    {
        registration_t *e = &r->entries[i];
        if (e->generation && r->status(e->fd) < 0)
            drop(r, e);
    }
}

static registration_t *find(registry_t *r, const char *name)
{
    for (unsigned i = 0; i < sizeof(r->entries) / sizeof(*r->entries); i++)
    {
        registration_t *e = &r->entries[i];
        if (strcmp(e->name, name) == 0)
        {
            if (!e->generation || r->status(e->fd) == 0)
                return e;
            drop(r, e);
            return NULL;
        }
    }
    return NULL;
}

int registry_publish(registry_t *r, const char *name, int fd, uint32_t rights,
                     uint32_t version, uint32_t owner, int dynamic, uint32_t *gen)
{
    if (!registry_name_valid(name) || !owner || !version || version > 65535)
        return -EINVAL;
    if (!rights || (rights & ~(ACCESS_IPC_CALL | ACCESS_IPC_SEND | ACCESS_WRITE)))
        return -EACCES;
    if (find(r, name))
        return -EEXIST;
    int rc = r->status(fd);
    if (rc < 0)
        return rc;
    registration_t *e = find(r, "");
    if (!e || r->sequence == 0xffffffffu)
        return -ENOSPC; /* never recycle a generation */
    strcpy(e->name, name);
    e->fd = fd;
    e->owner = owner;
    e->version = version;
    e->rights = rights;
    e->dynamic = dynamic;
    *gen = e->generation = ++r->sequence;
    return 0;
}

int registry_remove(registry_t *r, const char *name, uint32_t owner, uint32_t gen)
{
    if (!registry_name_valid(name))
        return -EINVAL;
    registration_t *e = find(r, name);
    if (!e)
        return -ENOENT;
    if (owner != e->owner || gen != e->generation)
        return -EACCES;
    drop(r, e);
    return 0;
}

int registry_lookup(registry_t *r, const char *name, uint32_t rights,
                    uint32_t version, uint32_t *gen)
{
    if (!registry_name_valid(name))
        return -EINVAL;
    registration_t *e = find(r, name);
    if (!e)
        return -ENOENT;
    if (!rights || (rights & ~e->rights))
        return -EACCES;
    if (version != e->version)
        return -ENOTSUP;
    *gen = e->generation;
    return e->fd;
}
