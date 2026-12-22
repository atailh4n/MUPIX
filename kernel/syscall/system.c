// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <arch/paging.h>

#include <cred.h>
#include <kernel/errno.h>
#include <kernel/audit.h>
#include <kernel/klog.h>
#include <kernel/kmalloc.h>
#include <kernel/random.h>
#include <kernel/task.h>
#include <kernel/utsname.h>

#include "internal.h"

/*
 * Caller's credential snapshot for a privilege check, or NULL.
 * The caller always releases it with cred_put().
 */
static cred_t *current_cred(void)
{
    return cred_current_get();
}

/** sys_reboot - Reboot the system (CAP_SYSTEM_SHUTDOWN) */
intptr_t sys_reboot(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    cred_t *cred = current_cred();
    if (!cred || !cred_has_cap(cred, CAP_SYSTEM_SHUTDOWN))
    {
        cred_put(cred);
        klog_audit(LOG_EVENT_AUTH_DENIED, -EPERM, "syscall",
                   "reboot denied");
        return -EPERM;
    }
    cred_put(cred);
    kmsg_emit("System rebooting...\n", 0x0F);
    return arch_power(POWER_MODE_RESET);
}

/**
 * sys_shutdown - Power the system off (CAP_SYSTEM_SHUTDOWN)
 */
intptr_t sys_shutdown(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                      uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    cred_t *cred = current_cred();
    if (!cred || !cred_has_cap(cred, CAP_SYSTEM_SHUTDOWN))
    {
        cred_put(cred);
        klog_audit(LOG_EVENT_AUTH_DENIED, -EPERM, "syscall",
                   "shutdown denied");
        return -EPERM;
    }
    cred_put(cred);
    kmsg_emit("System shutting down...\n", 0x0F);

    /* Only returns when the platform has no usable shutdown path. */
    return arch_power(POWER_MODE_OFF);
}

/*
 * Bounce buffer bound for one dmesg read.  The ring is 64 KiB and a text
 * line expands the header to ~40-100 bytes, so 256 KiB drains it with
 * room to spare without trusting a user-supplied size for allocation.
 */
#define DMESG_BOUNCE_MAX (256u * 1024u)

/**
 * sys_dmesg - Read the kernel log ring as text
 * Args: a0 = user buffer, a1 = capacity, a2 = user uint64_t cursor (or NULL)
 * Returns: number of bytes copied (excluding the NUL terminator), or a
 *          negative errno.
 */
intptr_t sys_dmesg(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;

    char *ubuf = (char *)a0;
    const size_t cap = (size_t)a1;
    uint64_t *ucursor = (uint64_t *)a2;

    /*
     * Reading the kernel log ring is CAP_SYSLOG (Auth-A A7-12).
     */
    cred_t *cred = cred_current_get();
    if (!cred || !cred_has_cap(cred, CAP_SYSLOG))
    {
        cred_put(cred);
        klog_audit(LOG_EVENT_AUTH_DENIED, -EPERM, "syscall",
                   "dmesg denied");
        return -EPERM;
    }
    cred_put(cred);

    if (!ubuf)
        return -EFAULT;
    if (cap <= 1 || cap > 0x7FFFFFFFu)
        return -EINVAL;

    size_t want = cap - 1;
    if (want > DMESG_BOUNCE_MAX)
        want = DMESG_BOUNCE_MAX;

    if (!paging_user_range_ok((uintptr_t)ubuf, want + 1, true))
        return -EFAULT;

    uint64_t cursor = 0;
    int have_cursor = 0;
    if (ucursor)
    {
        if (copy_from_user(&cursor, ucursor, sizeof(cursor)) < 0)
            return -EFAULT;
        have_cursor = 1;
    }

    char *kbuf = (char *)kmalloc(want + 1);
    if (!kbuf)
        return -ENOMEM;

    const size_t n = klog_read(kbuf, want, have_cursor ? &cursor : NULL);
    kbuf[n] = '\0';

    if (copy_to_user(ubuf, kbuf, n + 1) < 0)
    {
        kfree(kbuf);
        return -EFAULT;
    }
    kfree(kbuf);

    if (have_cursor && copy_to_user(ucursor, &cursor, sizeof(cursor)) < 0)
        return -EFAULT;

    return (intptr_t)n;
}

/*
 * getrandom(buf, len): fill a user buffer from the kernel CSPRNG.
 *
 * len is capped at MAX_RANDOM_REQUEST (a short buffer keeps the kernel
 * stack small and bounds the work one syscall can do).  The whole range
 * is validated up front so a bad pointer cannot produce a partial fill;
 * the bytes are then generated and copied in small chunks, each through
 * copy_to_user() (which brackets SUM on riscv64).
 */
#define MAX_RANDOM_REQUEST 4096
#define RANDOM_CHUNK 256

intptr_t sys_getrandom(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                       uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    uint8_t *ubuf = (uint8_t *)a0;
    size_t len = (size_t)a1;
    uint8_t tmp[RANDOM_CHUNK];
    size_t done = 0;

    if (len == 0)
        return 0;
    if (len > MAX_RANDOM_REQUEST)
        len = MAX_RANDOM_REQUEST;

    if (!paging_user_range_ok(a0, len, true))
        return -EFAULT;

    while (done < len)
    {
        size_t chunk = len - done;

        if (chunk > sizeof(tmp))
            chunk = sizeof(tmp);

        random_bytes(tmp, chunk);

        if (copy_to_user(ubuf + done, tmp, chunk) < 0)
        {
            memset_explicit(tmp, 0, sizeof(tmp));
            return done > 0 ? (intptr_t)done : -EFAULT;
        }

        done += chunk;
    }

    memset_explicit(tmp, 0, sizeof(tmp));
    return (intptr_t)done;
}

/*
 * uname(struct mupix_utsname *) - system identification.
 *
 * The struct is six 65-byte fields (kernel/utsname.h), all zero-filled
 * before the strings are copied, so no kernel stack bytes reach the user
 * buffer through the padding.
 */
intptr_t sys_uname(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    struct mupix_utsname u;

    if (!a0)
        return -EFAULT;
    if (!paging_user_range_ok(a0, sizeof(u), true))
        return -EFAULT;

    mupix_utsname_build(&u);
    if (copy_to_user((void *)a0, &u, sizeof(u)) < 0)
        return -EFAULT;
    return 0;
}
