// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stddef.h>
#include <stdint.h>

#include <arch/paging.h>
#include <arch/user.h>

#include <kernel/errno.h>
#include <kernel/sched.h>
#include <kernel/signal.h>
#include <kernel/syscall.h>

#include "internal.h"

/*
 * Signal syscalls (S2): sigaction, sigprocmask and sigreturn.
 *
 * The process-wide dispositions and the pending sets live in process_t and
 * are touched under sched_state_lock, so the sched helpers do the state
 * changes; this file only validates the user ABI and moves the copies.
 * The user-stack frame itself is arch-specific (arch/<arch>/kernel/signal.c).
 */

/*
 * sigaction(sig, act, oldact)
 *
 * Only SA_NODEFER and SA_RESETHAND are understood; any other sa_flags bit
 * is -EINVAL (plan 00 S3, the rest is 04).  A real handler must carry a
 * restorer (the libc sigreturn trampoline) because the kernel puts it as
 * the handler's return address.
 */
intptr_t sys_sigaction(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                       uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    struct mupix_sigaction ua, uo;
    struct k_sigaction ka, ko;
    int sig, rc;

    (void)a3; (void)a4; (void)a5;

    if (arg_to_i32(a0, &sig) < 0)
        return -EINVAL;
    if (!signal_valid(sig) || signal_uncatchable(sig))
        return -EINVAL;

    if (a1 != 0)
    {
        if (copy_from_user(&ua, (const void *)a1, sizeof(ua)) < 0)
            return -EFAULT;
        if (ua.sa_flags & ~(unsigned long)SA_SUPPORTED)
            return -EINVAL;
        if (ua.handler != SIG_DFL && ua.handler != SIG_IGN)
        {
            if (!ua.handler || (uintptr_t)ua.handler >= arch_user_limit())
                return -EFAULT;
            if (!ua.restorer || (uintptr_t)ua.restorer >= arch_user_limit())
                return -EINVAL;
        }

        ka.handler = ua.handler;
        ka.restorer = ua.restorer;
        ka.sa_mask = signal_mask_sanitize(ua.sa_mask);
        ka.sa_flags = (unsigned)ua.sa_flags;
    }

    rc = sched_sigaction(sig, a1 ? &ka : NULL, a2 ? &ko : NULL);
    if (rc < 0)
        return rc;

    if (a2 != 0)
    {
        uo.handler = ko.handler;
        uo.sa_mask = ko.sa_mask;
        uo.sa_flags = (unsigned long)ko.sa_flags;
        uo.restorer = ko.restorer;
        if (copy_to_user((void *)a2, &uo, sizeof(uo)) < 0)
            return -EFAULT;
    }
    return 0;
}

/*
 * sigprocmask(how, set, oldset)
 *
 * The old mask is copied out before the new one is installed, so an
 * -EFAULT leaves the thread's mask unchanged.  SIGKILL/SIGSTOP are
 * silently dropped from the requested set.
 */
intptr_t sys_sigprocmask(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    sched_task_t *cur = sched_get_current();
    sigset_t old, set, req;
    int how;
    int have_new = 0;

    (void)a3; (void)a4; (void)a5;

    if (!cur)
        return -ESRCH;
    if (arg_to_i32(a0, &how) < 0 || how < SIG_BLOCK || how > SIG_SETMASK)
        return -EINVAL;

    old = cur->sig_blocked;

    if (a1 != 0)
    {
        if (copy_from_user(&req, (const void *)a1, sizeof(req)) < 0)
            return -EFAULT;
        req = signal_mask_sanitize(req);

        switch (how)
        {
        case SIG_BLOCK:
            set = old | req;
            break;
        case SIG_UNBLOCK:
            set = old & ~req;
            break;
        default:
            set = req;
            break;
        }
        set = signal_mask_sanitize(set);
        have_new = 1;
    }

    if (a2 != 0 && copy_to_user((void *)a2, &old, sizeof(old)) < 0)
        return -EFAULT;

    if (have_new)
        cur->sig_blocked = set;
    return 0;
}

/*
 * sigreturn(frame)
 *
 * The trampoline passes the pointer to its stack frame.  The arch back end
 * validates it, restores the saved registers into the live trap frame and
 * hands back the old mask plus the saved result register.  A rejected
 * frame never returns to the trampoline: SIGSEGV is forced so the process
 * dies, exactly like Linux's bad-sigreturn path (no kernel panic).
 */
intptr_t sys_sigreturn(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                       uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    sched_task_t *cur = sched_get_current();
    sigset_t old_mask = 0;
    intptr_t ret;

    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    if (!cur || !cur->proc || !cur->user_regs)
        return -EINVAL;

    ret = arch_signal_restore_frame(cur->user_regs, a0, &old_mask);
    if (ret < 0)
    {
        sched_signal_force(SIGSEGV);
        return -EFAULT;
    }

    cur->sig_blocked = signal_mask_sanitize(old_mask);
    return ret;
}
