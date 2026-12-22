// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_SIGNAL_H
#define KERNEL_SIGNAL_H

#include <stdint.h>

/*
 * Signal core (plan 00 §3.1).
 *
 * The data model is shared by the process (thread group) and its threads:
 *
 *   process_t     sig_pending     process-directed pending set
 *                 sig_actions[]   one disposition per signal
 *                 pgid            process group (S5; session fields in 04)
 *                 group_stop_sig  0 = running, else the stop signal
 *   sched_task_t  sig_blocked     thread-directed mask
 *                 sig_pending     thread-directed pending set
 *
 * A signal is deliverable when it is in (process pending | thread
 * pending) and not in the thread's mask.  The lowest-numbered signal
 * wins; SIGKILL is always chosen first.  Only bits 1..31 are signals:
 * bit 0 is never used and there are no real-time signals.
 *
 * The numbers are Linux's asm-generic values, which is also what musl
 * uses on x86 and riscv.  Userland gets the same constants from libc's
 * signal.h in S2; this header is the kernel-side source of truth.
 *
 * S1 delivers only what the kernel can do without a user frame: default
 * terminate/stop/continue actions, SIGKILL/SIGSTOP special paths and the
 * pending/blocked bookkeeping.  S2 adds handler delivery: the user-stack
 * frame built by signal_deliver() on the way back to user mode, the per
 * architecture sigreturn restore, and the sigaction/sigprocmask/sigreturn
 * syscalls behind libc.
 */

typedef uint64_t sigset_t;

#define _NSIG 32
#define NSIG _NSIG

/* Bits 1..31; bit 0 is not a signal. */
#define SIGSET_FULL 0xFFFFFFFEull

#ifndef SIGHUP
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
#endif /* SIGHUP */

typedef void (*k_sighandler_t)(int);
typedef void (*k_sigrestorer_t)(void);

#ifndef SIG_DFL
#define SIG_DFL ((k_sighandler_t)0)
#endif
#ifndef SIG_IGN
#define SIG_IGN ((k_sighandler_t)1)
#endif
/* No restorer installed (SIG_DFL of the restorer field). */
#define SIG_RESTORER_DFL ((k_sigrestorer_t)0)

/*
 * sa_flags accepted by the S2 sigaction: only these two.  Every other
 * flag (SA_RESTART, SA_SIGINFO, SA_ONSTACK, ...) is -EINVAL until 04.
 */
#define SA_NODEFER   0x40000000u
#define SA_RESETHAND 0x80000000u
#define SA_SUPPORTED (SA_NODEFER | SA_RESETHAND)

struct k_sigaction
{
    k_sighandler_t handler;  /* SIG_DFL, SIG_IGN or a user handler */
    k_sigrestorer_t restorer; /* libc sigreturn trampoline (S2) */
    sigset_t sa_mask;        /* additional signals blocked in the handler */
    unsigned sa_flags;       /* SA_NODEFER | SA_RESETHAND */
};

/*
 * User ABI of sigaction(2) (syscall SYS_SIGACTION).  libc/include/signal.h
 * defines the same struct for userland; field order and types must match.
 * The kernel converts it to struct k_sigaction.
 */
struct mupix_sigaction
{
    k_sighandler_t handler;
    sigset_t sa_mask;
    unsigned long sa_flags;
    k_sigrestorer_t restorer;
};

/* sigprocmask(2) operations (Linux values). */
#define SIG_BLOCK   0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2

/* What the kernel does with a signal after the disposition is resolved. */
enum signal_action
{
    SIG_ACT_INVALID = -1,
    SIG_ACT_IGNORE = 0,
    SIG_ACT_TERMINATE,
    SIG_ACT_STOP,
    SIG_ACT_CONTINUE,
    SIG_ACT_HANDLER,
};

/* POSIX wait-status encoding (S6); see also the W* macros below. */
#define SIGNAL_WAIT_CONTINUED 0xffff

static inline int signal_valid(int sig)
{
    return sig > 0 && sig < _NSIG;
}

static inline sigset_t signal_mask(int sig)
{
    return signal_valid(sig) ? ((sigset_t)1 << sig) : (sigset_t)0;
}

/* SIGKILL and SIGSTOP can be neither caught nor blocked. */
static inline int signal_uncatchable(int sig)
{
    return sig == SIGKILL || sig == SIGSTOP;
}

static inline int signal_blockable(int sig)
{
    return signal_valid(sig) && !signal_uncatchable(sig);
}

/*
 * Bits a thread may really block: signals 1..31 except SIGKILL/SIGSTOP.
 * Applied to every mask that enters the kernel from userland (sigprocmask,
 * sigaction's sa_mask, sigreturn) so a corrupt mask can never hide the two
 * uncatchable signals.
 */
static inline sigset_t signal_mask_sanitize(sigset_t set)
{
    return set & SIGSET_FULL &
           ~(signal_mask(SIGKILL) | signal_mask(SIGSTOP));
}

static inline sigset_t signal_block_add(sigset_t set, int sig)
{
    return signal_blockable(sig) ? (set | signal_mask(sig)) : set;
}

static inline sigset_t signal_block_del(sigset_t set, int sig)
{
    return signal_valid(sig) ? (set & ~signal_mask(sig)) : set;
}

static inline int signal_blocked(sigset_t set, int sig)
{
    return (set & signal_mask(sig)) != 0;
}

/* (process pending | thread pending) - thread blocked.  SIGKILL and
 * SIGSTOP can never be blocked, even if a corrupt mask names them. */
static inline sigset_t signal_pending_effective(sigset_t process_pending,
                                               sigset_t thread_pending,
                                               sigset_t blocked)
{
    const sigset_t unblockable =
        signal_mask(SIGKILL) | signal_mask(SIGSTOP);

    return ((process_pending | thread_pending) & (~blocked | unblockable)) &
           SIGSET_FULL;
}

/*
 * Pick the next signal deterministically: SIGKILL always wins, otherwise
 * the lowest-numbered pending signal.  Returns 0 when nothing is pending.
 */
static inline int signal_select(sigset_t pending)
{
    pending &= SIGSET_FULL;

    if (pending & signal_mask(SIGKILL))
        return SIGKILL;

    for (int sig = 1; sig < _NSIG; sig++)
    {
        if (pending & signal_mask(sig))
            return sig;
    }
    return 0;
}

/* Default action of @sig (SIG_ACT_INVALID for a number outside 1..31). */
int signal_default_action(int sig);

/*
 * Resolve a disposition: SIG_IGN discards, SIG_DFL falls back to the
 * default action table, anything else is a handler.
 */
static inline int signal_resolve_action(const struct k_sigaction *act, int sig)
{
    if (!act || !signal_valid(sig))
        return SIG_ACT_IGNORE;
    if (act->handler == SIG_IGN)
        return SIG_ACT_IGNORE;
    if (act->handler == SIG_DFL)
        return signal_default_action(sig);
    return SIG_ACT_HANDLER;
}

/* Initialise every disposition to SIG_DFL (new process, PID 1). */
void signal_actions_init(struct k_sigaction actions[_NSIG]);

/* fork/clone: dispositions are copied; the caller resets the pending sets. */
void signal_actions_copy(struct k_sigaction dst[_NSIG],
                         const struct k_sigaction src[_NSIG]);

/*
 * execve: caught signals become SIG_DFL, ignored ones stay ignored, the
 * signal mask and the pending sets are preserved (S7).
 */
void signal_actions_exec(struct k_sigaction actions[_NSIG]);

/* fork/clone: the child starts with no pending signals (S7). */
static inline void signal_pending_reset(sigset_t *pending)
{
    if (pending)
        *pending = 0;
}

/*
 * Mask installed while a handler runs (S2's frame):
 *   old mask | sa_mask | {sig}, unless SA_NODEFER drops {sig}.
 */
static inline sigset_t signal_handler_mask(sigset_t old_mask,
                                           const struct k_sigaction *act,
                                           int sig)
{
    sigset_t mask = old_mask;

    if (act)
        mask |= act->sa_mask;
    if (!act || !(act->sa_flags & SA_NODEFER))
        mask |= signal_mask(sig);
    return signal_mask_sanitize(mask);
}

/*
 * A signal frame is only accepted by sigreturn when its header carries a
 * real signal number (1..31): a smashed or forged frame is rejected and
 * the caller is killed with SIGSEGV instead of returning to garbage.
 */
static inline int signal_frame_signum_valid(uint64_t signum)
{
    return signal_valid((int)signum);
}

/*
 * Group stop state (process_t.group_stop_sig).  The first stop signal is
 * kept until continue; a second stop while stopped changes nothing.
 * Returns 1 when the state changed to stopped, 0 otherwise.
 */
static inline int signal_group_stop_begin(int *group_stop_sig, int sig)
{
    if (!group_stop_sig || !signal_valid(sig) || *group_stop_sig != 0)
        return 0;
    *group_stop_sig = sig;
    return 1;
}

/* Returns the signal that had stopped the group, or 0 if it was running. */
static inline int signal_group_stop_end(int *group_stop_sig)
{
    const int prev = group_stop_sig ? *group_stop_sig : 0;

    if (group_stop_sig)
        *group_stop_sig = 0;
    return prev;
}

/* ---- wait status encoding ---- */

static inline int signal_wait_status_exit(int code)
{
    return (code & 0xff) << 8;
}

static inline int signal_wait_status_killed(int sig)
{
    return sig & 0x7f;
}

static inline int signal_wait_status_stopped(int sig)
{
    return ((sig & 0xff) << 8) | 0x7f;
}

static inline int signal_wait_status_continued(void)
{
    return SIGNAL_WAIT_CONTINUED;
}

/*
 * The W* macros interpret the POSIX encoding.  Legacy MUPIX exit statuses
 * are still raw (a normal exit code, or 128+sig for a signal death, whose
 * low 7 bits are the signal); S2 moves userland to the canonical encoding.
 */
/* ---- S2: user frame delivery and sigreturn ---- */

struct regs; /* saved user context; defined by the arch (arch/idt.h, trap.h) */

/*
 * signal_deliver - Deliver one pending signal on the way back to user mode
 *
 * Called by the architecture's return-to-user path with the saved user
 * frame, interrupts disabled and no locks held.  Applies a pending default
 * action (terminate/stop/continue/ignore) or, for a caught signal, builds
 * the handler frame on the user stack and redirects @r to the handler.
 * Never returns for a terminating signal.
 */
void signal_deliver(struct regs *r);

/*
 * arch_signal_setup_frame - Build the handler frame on the user stack
 *
 * Saves the interrupted context and @old_mask in the architecture frame,
 * then redirects @r to @handler with the signal number as its argument
 * and @restorer as its return address.  Returns 0, or -1 when the user
 * stack cannot hold the frame (the caller then kills the process).
 */
int arch_signal_setup_frame(struct regs *r, int sig, uintptr_t handler,
                            uintptr_t restorer, sigset_t old_mask);

/*
 * arch_signal_restore_frame - sigreturn: restore the context at @frame
 *
 * @frame is the user pointer the libc trampoline passed.  Validates and
 * reads the frame, restores the saved registers into @r and returns the
 * value the syscall return path must place in the result register (the
 * saved a0/eax).  @old_mask receives the mask saved at delivery.
 * Returns -EFAULT for a frame that is unreadable or not a signal frame;
 * nothing is restored in that case.
 */
intptr_t arch_signal_restore_frame(struct regs *r, uintptr_t frame,
                                   sigset_t *old_mask);

#ifndef WIFEXITED
#define WTERMSIG(s) ((s) & 0x7f)
#define WSTOPSIG(s) (((s) & 0xff00) >> 8)
#define WEXITSTATUS(s) (((s) & 0xff00) >> 8)
#define WIFEXITED(s) (WTERMSIG(s) == 0)
#define WIFSIGNALED(s) (((signed char)(WTERMSIG(s) + 1) >> 1) > 0)
#define WIFSTOPPED(s) (((s) & 0xff) == 0x7f)
#define WIFCONTINUED(s) ((s) == SIGNAL_WAIT_CONTINUED)
#endif

#endif /* KERNEL_SIGNAL_H */
