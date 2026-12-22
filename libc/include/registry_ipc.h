// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef MUPIX_REGISTRY_IPC_H
#define MUPIX_REGISTRY_IPC_H

#include <stdint.h>

/* IPC v2: op:8, requested rights:8, interface version:16, generation:32
 * in word 0 (low bits first). Words 1..3 hold a zero-padded component.
 * The reply carries signed status, generation and optionally a client cap. */
#define REGISTRY_PROTO 0x52454701u
#define REGISTRY_OPEN 1u
#define REGISTRY_PUBLISH 2u
#define REGISTRY_REMOVE 3u
#define REGISTRY_NAME_BYTES 24u
#define REGISTRY_ENV "MUPIX_REGISTRY="

static inline int registry_name_valid(const char *name)
{
    if (!name || !name[0])
        return 0;
    for (unsigned i = 0; name[i]; i++)
        if (i >= REGISTRY_NAME_BYTES || name[i] == '/')
            return 0;
    return 1;
}

#endif
