// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/sigcoretest/sigcoretest.c - guest test for the S2 signal frame.
 *
 * Exercises the user-visible signal surface on all three architectures:
 * sigaction/sigprocmask/raise, handler entry and return through the libc
 * sigreturn trampoline, mask save/restore, SA_NODEFER nesting,
 * SA_RESETHAND, blocked-signal deferral and the corrupt-frame death path.
 *
 * Every check prints PASS or FAIL; the final line is
 * "sigcoretest: PASS" or "sigcoretest: FAIL (n)".
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * Every test below is self-contained: handlers only touch these globals, and
 * the checks run after the raising syscall has returned (signal delivery
 * happens on the return path, so by then the handler has completed).
 */
static int g_failed;

/* Print one PASS/FAIL line and count the failure. */
static void check(const char *name, int ok)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok)
        g_failed++;
}

/* Spin for a while so timer ticks (and any delivery they would do) happen. */
static void spin(void)
{
    for (volatile int i = 0; i < 2000000; i++)
        ;
}

/* ------------------------------------------------------------------ */
/* Handlers                                                           */
/* ------------------------------------------------------------------ */

static volatile int g_hits;
static volatile int g_nested;
static volatile int g_mask_ok;

static void handler_count(int sig)
{
    (void)sig;
    g_hits++;
}

static void handler_mask(int sig)
{
    sigset_t cur;

    (void)sig;
    g_hits++;
    if (sigprocmask(SIG_BLOCK, 0, &cur) != 0)
        return;
    g_mask_ok = sigismember(&cur, SIGUSR1) == 1 &&
                sigismember(&cur, SIGUSR2) == 1 &&
                sigismember(&cur, SIGTERM) == 1;
}

static void handler_nested(int sig)
{
    g_nested++;
    if (g_nested == 1)
        raise(sig); /* SA_NODEFER: delivered again before this one returns */
}

/* ------------------------------------------------------------------ */
/* Tests                                                              */
/* ------------------------------------------------------------------ */

static void install(int sig, void (*fn)(int), unsigned long flags, int mask_sig)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = fn;
    sa.sa_flags = flags;
    sigemptyset(&sa.sa_mask);
    if (mask_sig)
        sigaddset(&sa.sa_mask, mask_sig);
    if (sigaction(sig, &sa, 0) != 0)
        check("sigaction install", 0);
}

static void test_handler_runs_and_returns(void)
{
    install(SIGUSR1, handler_count, 0, 0);

    g_hits = 0;
    check("raise returns 0", raise(SIGUSR1) == 0);
    check("handler ran exactly once", g_hits == 1);
}

static void test_mask_save_restore(void)
{
    sigset_t pre, cur;

    sigemptyset(&pre);
    sigaddset(&pre, SIGTERM);
    check("set initial mask", sigprocmask(SIG_SETMASK, &pre, 0) == 0);

    install(SIGUSR1, handler_mask, 0, SIGUSR2);

    g_hits = 0;
    g_mask_ok = 0;
    raise(SIGUSR1);
    check("handler ran", g_hits == 1);
    check("handler mask = old | sa_mask | signal", g_mask_ok);

    check("query mask", sigprocmask(SIG_BLOCK, 0, &cur) == 0);
    check("mask restored after sigreturn", cur == pre);

    check("clear mask", sigprocmask(SIG_SETMASK, &(sigset_t){0}, 0) == 0);
}

static void test_sa_nodefer(void)
{
    install(SIGUSR1, handler_nested, SA_NODEFER, 0);

    g_nested = 0;
    raise(SIGUSR1);
    check("SA_NODEFER delivers a nested signal", g_nested == 2);
}

static void test_blocked_then_unblocked(void)
{
    sigset_t set;

    install(SIGUSR1, handler_count, 0, 0);

    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    check("block SIGUSR1", sigprocmask(SIG_BLOCK, &set, 0) == 0);

    g_hits = 0;
    raise(SIGUSR1);
    spin();
    check("blocked signal stays pending", g_hits == 0);

    check("unblock SIGUSR1", sigprocmask(SIG_UNBLOCK, &set, 0) == 0);
    check("pending signal delivered on unblock", g_hits == 1);
}

static void test_sa_resethand(void)
{
    int pid = fork();
    int st = 0;

    if (pid == 0)
    {
        install(SIGUSR1, handler_count, SA_RESETHAND, 0);
        raise(SIGUSR1); /* caught */
        raise(SIGUSR1); /* disposition is SIG_DFL now: terminates */
        exit(0);
    }
    if (pid < 0)
    {
        check("fork for SA_RESETHAND", 0);
        return;
    }
    waitpid(pid, &st, 0);
    check("SA_RESETHAND resets to SIG_DFL",
          WIFSIGNALED(st) && WTERMSIG(st) == SIGUSR1);
}

static void test_blocked_default_dies(void)
{
    int pid = fork();
    int st = 0;

    if (pid == 0)
    {
        /*
         * Reset SIGUSR1 to SIG_DFL (terminate) -- an earlier test installed
         * a handler and fork copies dispositions -- then block it: the
         * action is deferred and unblocking must apply it from the
         * delivery path.
         */
        struct sigaction dfl;
        sigset_t set;

        memset(&dfl, 0, sizeof(dfl));
        dfl.sa_handler = SIG_DFL;
        sigaction(SIGUSR1, &dfl, 0);

        sigemptyset(&set);
        sigaddset(&set, SIGUSR1);
        sigprocmask(SIG_BLOCK, &set, 0);
        raise(SIGUSR1);
        sigprocmask(SIG_UNBLOCK, &set, 0);
        exit(0);
    }
    if (pid < 0)
    {
        check("fork for blocked default", 0);
        return;
    }
    waitpid(pid, &st, 0);
    check("unblocked default-terminate signal kills",
          WIFSIGNALED(st) && WTERMSIG(st) == SIGUSR1);
}

static void test_bad_frame_dies(void)
{
    int pid = fork();
    int st = 0;

    if (pid == 0)
    {
        /*
         * Call sigreturn with a frame pointer that cannot be a signal
         * frame.  The kernel must reject it and kill us with SIGSEGV
         * instead of panicking or looping in the trampoline.
         */
        syscall(SYS_SIGRETURN, 0, 0, 0);
        exit(0); /* only reached if sigreturn wrongly succeeded */
    }
    if (pid < 0)
    {
        check("fork for bad frame", 0);
        return;
    }
    waitpid(pid, &st, 0);
    check("corrupt sigreturn frame kills the process",
          WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV);
}

static void test_validation(void)
{
    struct sigaction sa, old;
    sigset_t cur;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handler_count;

    errno = 0;
    check("SIGKILL cannot be caught",
          sigaction(SIGKILL, &sa, 0) == -1 && errno == EINVAL);
    errno = 0;
    check("SIGSTOP cannot be caught",
          sigaction(SIGSTOP, &sa, 0) == -1 && errno == EINVAL);

    sa.sa_flags = 0x10000000u; /* SA_RESTART: unsupported in 00 */
    errno = 0;
    check("unsupported sa_flags is EINVAL",
          sigaction(SIGUSR2, &sa, 0) == -1 && errno == EINVAL);

    sa.sa_flags = 0;
    check("install SIGUSR2", sigaction(SIGUSR2, &sa, 0) == 0);
    check("read back SIGUSR2", sigaction(SIGUSR2, 0, &old) == 0 &&
                                   old.sa_handler == handler_count &&
                                   old.sa_restorer != 0);

    sigemptyset(&cur);
    sigaddset(&cur, SIGKILL);
    sigaddset(&cur, SIGSTOP);
    sigaddset(&cur, SIGUSR1);
    check("mask with only unblockables is accepted",
          sigprocmask(SIG_SETMASK, &cur, 0) == 0);
    check("query mask", sigprocmask(SIG_BLOCK, 0, &cur) == 0);
    check("SIGKILL/SIGSTOP never enter the mask",
          !sigismember(&cur, SIGKILL) && !sigismember(&cur, SIGSTOP) &&
              sigismember(&cur, SIGUSR1));
    check("reset mask", sigprocmask(SIG_SETMASK, &(sigset_t){0}, 0) == 0);
}

/* Run the whole signal surface and print the final verdict. */
int main(void)
{
    printf("sigcoretest: signal frame, mask and sigreturn\n");

    test_handler_runs_and_returns();
    test_mask_save_restore();
    test_sa_nodefer();
    test_blocked_then_unblocked();
    test_sa_resethand();
    test_blocked_default_dies();
    test_bad_frame_dies();
    test_validation();

    if (g_failed == 0)
    {
        printf("sigcoretest: PASS\n");
        return 0;
    }
    printf("sigcoretest: FAIL (%d)\n", g_failed);
    return 1;
}
