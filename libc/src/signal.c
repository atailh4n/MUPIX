// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>

/*
 * Signal wrappers (S2).  The kernel entry points are SYS_SIGACTION,
 * SYS_SIGPROCMASK and SYS_SIGRETURN (libc/include/unistd.h mirrors the
 * numbers from kernel/include/kernel/syscall.h).
 *
 * sigaction() always supplies the restorer: the kernel places it as the
 * handler's return address, and __sigreturn_trampoline (per-arch asm) is
 * what issues SYS_SIGRETURN with the frame pointer.
 */

extern void __sigreturn_trampoline(void);

/* Install/read a disposition; always supply the kernel-facing restorer. */
int sigaction(int sig, const struct sigaction *act, struct sigaction *oldact)
{
    struct sigaction tmp;

    if (act)
    {
        tmp = *act;
        if (!tmp.sa_restorer)
            tmp.sa_restorer = __sigreturn_trampoline;
        act = &tmp;
    }

    return (int)syscall(SYS_SIGACTION, (uintptr_t)sig, (uintptr_t)act,
                        (uintptr_t)oldact);
}

/* Change/query the calling thread's signal mask (SIG_BLOCK/UNBLOCK/SETMASK). */
int sigprocmask(int how, const sigset_t *set, sigset_t *oldset)
{
    return (int)syscall(SYS_SIGPROCMASK, (uintptr_t)how, (uintptr_t)set,
                        (uintptr_t)oldset);
}

/* Send @sig to the calling process (POSIX raise is just kill(getpid())). */
int raise(int sig)
{
    return kill(getpid(), sig);
}
