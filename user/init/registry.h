// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef MUPIX_INIT_REGISTRY_H
#define MUPIX_INIT_REGISTRY_H

#include <registry_ipc.h>

/* Serialized by init's event loop. Supervisor entries borrow their fd.
 * A dynamic registration owns one transferred client capability. */
typedef struct {
    char name[REGISTRY_NAME_BYTES + 1];
    int fd;
    uint32_t owner, generation, version, rights;
    int dynamic;
} registration_t;

typedef struct {
    registration_t entries[48];
    uint32_t sequence;
    int (*status)(int fd);
    void (*release)(int fd);
} registry_t;

void registry_sweep(registry_t *r);
int registry_publish(registry_t *r, const char *name, int fd, uint32_t rights,
                     uint32_t version, uint32_t owner, int dynamic, uint32_t *gen);
int registry_remove(registry_t *r, const char *name, uint32_t owner, uint32_t gen);
int registry_lookup(registry_t *r, const char *name, uint32_t rights,
                    uint32_t version, uint32_t *gen);
#endif
