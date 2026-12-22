// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef _MUPIX_PROBE_H
#define _MUPIX_PROBE_H

#include <stddef.h>
#include <stdint.h>

/*
 * Userland side of SYS_PROBE (kernel/include/kernel/probe.h).
 *
 * Unlike most libc wrappers, the probe helpers return the kernel's count on
 * success and -1 with errno on failure (the standard libc translation).
 * The ABI records are fixed-width and pointer-free; keep this file in sync
 * with kernel/include/kernel/probe.h and kernel/include/kernel/syscall.h.
 */

#define MUPIX_PROBE_NAME_MAX 24

typedef struct
{
    uint32_t id;
    uint32_t enabled;
    uint64_t count;
    char     name[MUPIX_PROBE_NAME_MAX];
} mupix_probe_info_t;

typedef struct
{
    uint32_t id;
    uint32_t cpu;
    uint64_t arg;
    uint64_t timestamp_ns;
} mupix_probe_event_t;

#define PROBE_OP_LIST  0
#define PROBE_OP_SET   1
#define PROBE_OP_READ  2
#define PROBE_OP_CLEAR 3

/* Copy the probe table into @out (at most @max records). */
int probe_list(mupix_probe_info_t *out, size_t max);
/* Enable (@enabled != 0) or disable one probe point. */
int probe_set(uint32_t id, int enabled);
/* Drain up to @max ring events into @out. */
int probe_read(mupix_probe_event_t *out, size_t max);
/* Reset counters and the event ring. */
int probe_clear(void);

#endif /* _MUPIX_PROBE_H */
