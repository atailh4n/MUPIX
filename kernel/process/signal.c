// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/signal.h>

/*
 * Default actions (plan 00 S2), POSIX's table without core dumps:
 *
 *   terminate  the usual fatal signals
 *   ignore     SIGCHLD, SIGURG, SIGWINCH
 *   stop       SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU
 *   continue   SIGCONT
 *
 * Slot 0 is never a signal and stays ignore.
 */
static const signed char default_actions[_NSIG] = {
    [SIGHUP] = SIG_ACT_TERMINATE,
    [SIGINT] = SIG_ACT_TERMINATE,
    [SIGQUIT] = SIG_ACT_TERMINATE,
    [SIGILL] = SIG_ACT_TERMINATE,
    [SIGTRAP] = SIG_ACT_TERMINATE,
    [SIGABRT] = SIG_ACT_TERMINATE,
    [SIGBUS] = SIG_ACT_TERMINATE,
    [SIGFPE] = SIG_ACT_TERMINATE,
    [SIGKILL] = SIG_ACT_TERMINATE,
    [SIGUSR1] = SIG_ACT_TERMINATE,
    [SIGSEGV] = SIG_ACT_TERMINATE,
    [SIGUSR2] = SIG_ACT_TERMINATE,
    [SIGPIPE] = SIG_ACT_TERMINATE,
    [SIGALRM] = SIG_ACT_TERMINATE,
    [SIGTERM] = SIG_ACT_TERMINATE,
    [SIGSTKFLT] = SIG_ACT_TERMINATE,
    [SIGCHLD] = SIG_ACT_IGNORE,
    [SIGCONT] = SIG_ACT_CONTINUE,
    [SIGSTOP] = SIG_ACT_STOP,
    [SIGTSTP] = SIG_ACT_STOP,
    [SIGTTIN] = SIG_ACT_STOP,
    [SIGTTOU] = SIG_ACT_STOP,
    [SIGURG] = SIG_ACT_IGNORE,
    [SIGXCPU] = SIG_ACT_TERMINATE,
    [SIGXFSZ] = SIG_ACT_TERMINATE,
    [SIGVTALRM] = SIG_ACT_TERMINATE,
    [SIGPROF] = SIG_ACT_TERMINATE,
    [SIGWINCH] = SIG_ACT_IGNORE,
    [SIGIO] = SIG_ACT_TERMINATE,
    [SIGPWR] = SIG_ACT_TERMINATE,
    [SIGSYS] = SIG_ACT_TERMINATE,
};

int signal_default_action(int sig)
{
    if (!signal_valid(sig))
        return SIG_ACT_INVALID;
    return default_actions[sig];
}

void signal_actions_init(struct k_sigaction actions[_NSIG])
{
    if (!actions)
        return;

    for (int sig = 0; sig < _NSIG; sig++)
    {
        actions[sig].handler = SIG_DFL;
        actions[sig].restorer = SIG_RESTORER_DFL;
        actions[sig].sa_mask = 0;
        actions[sig].sa_flags = 0;
    }
}

void signal_actions_copy(struct k_sigaction dst[_NSIG],
                         const struct k_sigaction src[_NSIG])
{
    if (!dst || !src)
        return;

    for (int sig = 0; sig < _NSIG; sig++)
        dst[sig] = src[sig];
}

void signal_actions_exec(struct k_sigaction actions[_NSIG])
{
    if (!actions)
        return;

    /*
     * POSIX: signals that were caught are reset to the default action;
     * ignored signals stay ignored.  The pending set and the thread's
     * mask are untouched (the caller keeps them).
     */
    for (int sig = 0; sig < _NSIG; sig++)
    {
        if (signal_uncatchable(sig) || actions[sig].handler != SIG_IGN)
            actions[sig].handler = SIG_DFL;
        actions[sig].restorer = SIG_RESTORER_DFL;
        actions[sig].sa_mask = 0;
        actions[sig].sa_flags = 0;
    }
}
