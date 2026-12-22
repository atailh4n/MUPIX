// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_PROBE_H
#define KERNEL_PROBE_H

#include <kernel/config.h>

#include <stddef.h>
#include <stdint.h>

/*
 * Probe points (kprobes-like).
 *
 * A probe point is a named place in the kernel that records an argument in
 * a small ring buffer when enabled.  The debug profile compiles the registry
 * in; user/probe lists, toggles and drains it through SYS_PROBE.  In a normal
 * kernel probe_emit() is an empty inline, so the call site costs nothing.
 */

#define MUPIX_PROBE_NAME_MAX 24

typedef enum
{
    PROBE_KMALLOC_BAD_FREE = 0,
    PROBE_PAGE_FAULT,
    PROBE_SYSCALL_UNKNOWN,
    PROBE_COUNT
} probe_id_t;

/* ABI: fixed-width, pointer-free record (40 bytes). */
typedef struct
{
    uint32_t id;
    uint32_t enabled;
    uint64_t count;
    char     name[MUPIX_PROBE_NAME_MAX];
} mupix_probe_info_t;

/* ABI: fixed-width, pointer-free event record (24 bytes). */
typedef struct
{
    uint32_t id;
    uint32_t cpu;
    uint64_t arg;
    uint64_t timestamp_ns;
} mupix_probe_event_t;

/* SYS_PROBE operations. */
#define PROBE_OP_LIST  0
#define PROBE_OP_SET   1
#define PROBE_OP_READ  2
#define PROBE_OP_CLEAR 3

#if CONFIG_PROBES

void probe_emit(probe_id_t id, uintptr_t arg);
size_t probe_info(mupix_probe_info_t *out, size_t max);
size_t probe_read(mupix_probe_event_t *out, size_t max);
int probe_set(uint32_t id, int enabled);
int probe_clear(void);

#else

static inline void probe_emit(probe_id_t id, uintptr_t arg)
{
    (void)id;
    (void)arg;
}

#endif /* CONFIG_PROBES */

#endif /* KERNEL_PROBE_H */
