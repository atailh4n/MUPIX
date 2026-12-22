// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_QUERY_H
#define KERNEL_QUERY_H

#include <stddef.h>
#include <stdint.h>

#include <cred.h>
#include <query.h>

/*
 * Pure policy helpers of the information-class syscall (task 02 §3.4).
 *
 * They live in a header, not in kernel/syscall/query.c, so the host test
 * suite (tests/test_query.c) exercises the exact rules the kernel runs:
 * the authority matrix and the visibility filter that SYS_QUERY_ALL
 * applies BEFORE counting.
 *
 * Authority for a process class:
 *   - the caller's own process is always allowed;
 *   - otherwise the target's effective uid must equal the caller's;
 *   - otherwise the caller's EFFECTIVE capability set must contain
 *     CAP_DAC_READ_SEARCH (CAP_DAC_OVERRIDE deliberately grants nothing).
 */

/* May @caller read information about a process with credential @target? */
static inline int query_cred_can_read(const cred_t *caller,
                                      const cred_t *target,
                                      int same_process)
{
    if (same_process)
        return 1;
    if (!caller)
        return 0;
    if (target && caller->euid == target->euid)
        return 1;
    return cred_has_cap(caller, CAP_DAC_READ_SEARCH) ? 1 : 0;
}

/* ENDPOINT_LIST is the only class that needs a capability of its own. */
static inline int query_cred_can_list_endpoints(const cred_t *caller)
{
    return cred_has_cap(caller, CAP_DAC_READ_SEARCH) ? 1 : 0;
}

/*
 * Copy a kernel string into a fixed-width ABI field: always
 * NUL-terminated, truncated to @cap - 1 bytes.  The destination is fully
 * zeroed first so padding never leaks kernel memory.
 */
static inline void query_name_copy(char *dst, size_t cap, const char *src)
{
    size_t n = 0;

    if (!dst || cap == 0)
        return;
    for (size_t i = 0; i < cap; i++)
        dst[i] = '\0';
    if (!src)
        return;
    while (n + 1 < cap && src[n])
    {
        dst[n] = src[n];
        n++;
    }
}

#endif /* KERNEL_QUERY_H */
