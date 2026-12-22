// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * SYS_PROBE - userland control of the kernel probe-point registry.
 *
 * The kernel-side registry lives in kernel/debug/probe.c and is compiled
 * only when CONFIG_PROBES is on.  This handler always exists so the ABI
 * slot is stable, and returns -ENOSYS in a normal build.
 */
#include <stddef.h>
#include <stdint.h>

#include <kernel/config.h>
#include <kernel/audit.h>
#include <kernel/errno.h>
#include <kernel/probe.h>
#include <kernel/task.h>

#include <cred.h>

#include "internal.h"

#define PROBE_READ_MAX 64

intptr_t sys_probe(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;

#if !CONFIG_PROBES
    (void)a0; (void)a1; (void)a2;
    return -ENOSYS;
#else
    /* Probe registry control is a kernel-log facility: CAP_SYSLOG. */
    cred_t *cred = cred_current_get();
    if (!cred || !cred_has_cap(cred, CAP_SYSLOG))
    {
        cred_put(cred);
        klog_audit(LOG_EVENT_AUTH_DENIED, -EPERM, "syscall",
                   "probe control denied");
        return -EPERM;
    }
    cred_put(cred);

    switch (a0)
    {
    case PROBE_OP_LIST:
    {
        if (!a1)
            return -EFAULT;
        if ((size_t)a2 < sizeof(mupix_probe_info_t))
            return -ERANGE;

        mupix_probe_info_t info[PROBE_COUNT];
        const size_t n = probe_info(info, (size_t)PROBE_COUNT);
        const size_t bytes = n * sizeof(info[0]);
        if ((size_t)a2 < bytes)
            return -ERANGE;
        if (copy_to_user((void *)a1, info, bytes) < 0)
            return -EFAULT;
        return (intptr_t)n;
    }
    case PROBE_OP_SET:
        if (a1 >= (uintptr_t)PROBE_COUNT || a2 > 1u)
            return -EINVAL;
        if (probe_set((uint32_t)a1, (int)a2) < 0)
            return -EINVAL;
        return 0;
    case PROBE_OP_READ:
    {
        if (!a1)
            return -EFAULT;
        size_t max = (size_t)a2 / sizeof(mupix_probe_event_t);
        if (max == 0)
            return -ERANGE;
        if (max > PROBE_READ_MAX)
            max = PROBE_READ_MAX;

        mupix_probe_event_t events[PROBE_READ_MAX];
        const size_t n = probe_read(events, max);
        const size_t bytes = n * sizeof(events[0]);
        if (bytes != 0 && copy_to_user((void *)a1, events, bytes) < 0)
            return -EFAULT;
        return (intptr_t)n;
    }
    case PROBE_OP_CLEAR:
        return (intptr_t)probe_clear();
    default:
        return -EINVAL;
    }
#endif
}
