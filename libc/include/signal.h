// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef SIGNAL_H
#define SIGNAL_H

#include <stdint.h>

/*
 * Signals (S2 surface).
 *
 * sigset_t is the kernel's 64-bit set and the numbers are Linux's
 * asm-generic values, shared by i386, amd64 and riscv64 (the kernel side is
 * kernel/include/kernel/signal.h).  Only the classic signals 1..31 exist:
 * no real-time signals.
 *
 * The 00 scope is sigaction/sigprocmask/raise/kill plus the set helpers.
 * sigsuspend/sigpending, SA_RESTART, SA_SIGINFO and the rest are 04.
 */

typedef uint64_t sigset_t;

#define _NSIG 32
#define NSIG _NSIG

#define SIGHUP 1
#define SIGINT 2
#define SIGQUIT 3
#define SIGILL 4
#define SIGTRAP 5
#define SIGABRT 6
#define SIGBUS 7
#define SIGFPE 8
#define SIGKILL 9
#define SIGUSR1 10
#define SIGSEGV 11
#define SIGUSR2 12
#define SIGPIPE 13
#define SIGALRM 14
#define SIGTERM 15
#define SIGSTKFLT 16
#define SIGCHLD 17
#define SIGCONT 18
#define SIGSTOP 19
#define SIGTSTP 20
#define SIGTTIN 21
#define SIGTTOU 22
#define SIGURG 23
#define SIGXCPU 24
#define SIGXFSZ 25
#define SIGVTALRM 26
#define SIGPROF 27
#define SIGWINCH 28
#define SIGIO 29
#define SIGPWR 30
#define SIGSYS 31

#define SIG_DFL ((void (*)(int))0)
#define SIG_IGN ((void (*)(int))1)
#define SIG_ERR ((void (*)(int))-1)

/* Only these two are accepted by sigaction; everything else is EINVAL. */
#define SA_NODEFER  0x40000000u
#define SA_RESETHAND 0x80000000u

/*
 * Mirrors struct mupix_sigaction in the kernel: same field order and
 * types.  sa_restorer is filled in by sigaction() with the libc sigreturn
 * trampoline when the caller leaves it NULL.
 */
struct sigaction
{
    void (*sa_handler)(int);
    sigset_t sa_mask;
    unsigned long sa_flags;
    void (*sa_restorer)(void);
};

/* sigprocmask operations (Linux values). */
#define SIG_BLOCK 0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2

int sigaction(int sig, const struct sigaction *act,
              struct sigaction *oldact);
int sigprocmask(int how, const sigset_t *set, sigset_t *oldset);
int raise(int sig);

/* kill(2) is also declared in unistd.h. */
int kill(int pid, int sig);

static inline int sigemptyset(sigset_t *set)
{
    if (!set)
        return -1;
    *set = 0;
    return 0;
}

static inline int sigfillset(sigset_t *set)
{
    if (!set)
        return -1;
    *set = (sigset_t)0xFFFFFFFEull; /* bits 1..31 */
    return 0;
}

static inline int sigaddset(sigset_t *set, int sig)
{
    if (!set || sig <= 0 || sig >= _NSIG)
        return -1;
    *set |= (sigset_t)1 << sig;
    return 0;
}

static inline int sigdelset(sigset_t *set, int sig)
{
    if (!set || sig <= 0 || sig >= _NSIG)
        return -1;
    *set &= ~((sigset_t)1 << sig);
    return 0;
}

static inline int sigismember(const sigset_t *set, int sig)
{
    if (!set || sig <= 0 || sig >= _NSIG)
        return -1;
    return (*set & ((sigset_t)1 << sig)) != 0;
}

#endif /* SIGNAL_H */
