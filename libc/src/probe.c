// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * libc/src/probe.c - SYS_PROBE wrappers (probe-point registry).
 *
 * The kernel takes byte capacities, not record counts, so the ABI stays
 * independent of the libc's struct sizes.  syscall5() applies the standard
 * negative-errno -> -1 + errno translation.
 */
#include <probe.h>

#include <stdint.h>

extern uintptr_t syscall5(uintptr_t num, uintptr_t a, uintptr_t b,
                          uintptr_t c, uintptr_t d, uintptr_t e);

#define SYS_PROBE_NUM 109u
#define PROBE_MAX_RECORDS 64u

static int probe_call(uintptr_t op, uintptr_t a, uintptr_t b, uintptr_t c)
{
    return (int)syscall5(SYS_PROBE_NUM, op, a, b, c, 0);
}

int probe_list(mupix_probe_info_t *out, size_t max)
{
    if (!out)
        return probe_call(PROBE_OP_LIST, 0, 0, 0);
    if (max > PROBE_MAX_RECORDS)
        max = PROBE_MAX_RECORDS;
    return probe_call(PROBE_OP_LIST, (uintptr_t)out,
                      (uintptr_t)(max * sizeof(*out)), 0);
}

int probe_set(uint32_t id, int enabled)
{
    return probe_call(PROBE_OP_SET, (uintptr_t)id,
                      (uintptr_t)(enabled != 0), 0);
}

int probe_read(mupix_probe_event_t *out, size_t max)
{
    if (!out)
        return probe_call(PROBE_OP_READ, 0, 0, 0);
    if (max > PROBE_MAX_RECORDS)
        max = PROBE_MAX_RECORDS;
    return probe_call(PROBE_OP_READ, (uintptr_t)out,
                      (uintptr_t)(max * sizeof(*out)), 0);
}

int probe_clear(void)
{
    return probe_call(PROBE_OP_CLEAR, 0, 0, 0);
}
