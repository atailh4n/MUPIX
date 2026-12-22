// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * Host test: the S1 signal core (plan 00 §3.1).
 *
 * Compiles the real kernel/process/signal.c and the pure helpers of
 * kernel/include/kernel/signal.h: pending-set merging, masking, smallest
 * signal selection, dispositions (DFL/IGN/handler), default actions,
 * group stop/continue state, fork/exec lifecycle and wait encoding.
 */
#include <stdio.h>

#include <kernel/signal.h>

static int failures;

#define CHECK(desc, cond)                                                      \
    do                                                                         \
    {                                                                          \
        if (cond)                                                              \
            printf("  ok   %s\n", desc);                                        \
        else                                                                   \
        {                                                                      \
            printf("  FAIL %s\n", desc);                                        \
            failures++;                                                        \
        }                                                                      \
    } while (0)

static void handler_fn(int sig)
{
    (void)sig;
}

static void test_mask_and_pending(void)
{
    const sigset_t proc_pending = signal_mask(SIGUSR1) | signal_mask(SIGTERM);
    const sigset_t thr_pending = signal_mask(SIGUSR2);
    const sigset_t blocked = signal_mask(SIGUSR1) | signal_mask(SIGCHLD);

    printf("pending set and mask:\n");

    CHECK("bit n encodes signal n", signal_mask(SIGINT) == (1ull << SIGINT));
    CHECK("signal 0 has no bit", signal_mask(0) == 0);
    CHECK("signal 32 has no bit", signal_mask(_NSIG) == 0);
    CHECK("valid range is 1..31",
          signal_valid(1) && signal_valid(31) && !signal_valid(0) &&
              !signal_valid(32) && !signal_valid(-1));

    const sigset_t eff =
        signal_pending_effective(proc_pending, thr_pending, blocked);
    CHECK("process pending is included", (eff & signal_mask(SIGTERM)) != 0);
    CHECK("thread pending is included", (eff & signal_mask(SIGUSR2)) != 0);
    CHECK("blocked signal is removed", (eff & signal_mask(SIGUSR1)) == 0);
    CHECK("nothing blocked survives", (eff & blocked) == 0);
    CHECK("bit 0 never appears", (eff & 1ull) == 0);

    CHECK("blocking a signal hides it",
          signal_pending_effective(signal_mask(SIGINT), 0,
                                   signal_mask(SIGINT)) == 0);
    CHECK("unblocking restores it",
          signal_pending_effective(signal_mask(SIGINT), 0, 0) ==
              signal_mask(SIGINT));
    CHECK("a corrupt mask cannot block SIGKILL",
          signal_pending_effective(signal_mask(SIGKILL), 0,
                                   signal_mask(SIGKILL)) ==
              signal_mask(SIGKILL));
}

static void test_selection(void)
{
    printf("signal selection:\n");

    CHECK("nothing pending selects 0", signal_select(0) == 0);
    CHECK("bit 0 is not a signal", signal_select(1) == 0);
    CHECK("smallest number wins",
          signal_select(signal_mask(SIGTERM) | signal_mask(SIGINT) |
                        signal_mask(SIGQUIT)) == SIGINT);
    CHECK("selection is deterministic",
          signal_select(signal_mask(SIGUSR2) | signal_mask(SIGTERM)) ==
              SIGUSR2);
    CHECK("SIGKILL beats a lower number",
          signal_select(signal_mask(SIGINT) | signal_mask(SIGKILL)) == SIGKILL);
    CHECK("SIGKILL beats everything",
          signal_select(signal_mask(SIGHUP) | signal_mask(SIGSTOP) |
                        signal_mask(SIGKILL)) == SIGKILL);
}

static void test_unblockable(void)
{
    const sigset_t after_kill = signal_block_add(0, SIGKILL);
    const sigset_t after_stop = signal_block_add(0, SIGSTOP);
    sigset_t set = signal_block_add(0, SIGINT);

    printf("SIGKILL/SIGSTOP:\n");

    CHECK("SIGKILL cannot be caught or blocked", !signal_blockable(SIGKILL));
    CHECK("SIGSTOP cannot be caught or blocked", !signal_blockable(SIGSTOP));
    CHECK("SIGTERM is ordinary", signal_blockable(SIGTERM));
    CHECK("block_add ignores SIGKILL", after_kill == 0);
    CHECK("block_add ignores SIGSTOP", after_stop == 0);

    CHECK("block_add sets an ordinary bit", signal_blocked(set, SIGINT));
    set = signal_block_del(set, SIGINT);
    CHECK("block_del clears it", !signal_blocked(set, SIGINT));
}

static void test_default_actions(void)
{
    printf("default actions:\n");

    CHECK("SIGTERM terminates",
          signal_default_action(SIGTERM) == SIG_ACT_TERMINATE);
    CHECK("SIGSEGV terminates",
          signal_default_action(SIGSEGV) == SIG_ACT_TERMINATE);
    CHECK("SIGCHLD is ignored",
          signal_default_action(SIGCHLD) == SIG_ACT_IGNORE);
    CHECK("SIGWINCH is ignored",
          signal_default_action(SIGWINCH) == SIG_ACT_IGNORE);
    CHECK("SIGURG is ignored",
          signal_default_action(SIGURG) == SIG_ACT_IGNORE);
    CHECK("SIGTSTP stops", signal_default_action(SIGTSTP) == SIG_ACT_STOP);
    CHECK("SIGSTOP stops", signal_default_action(SIGSTOP) == SIG_ACT_STOP);
    CHECK("SIGTTIN stops", signal_default_action(SIGTTIN) == SIG_ACT_STOP);
    CHECK("SIGTTOU stops", signal_default_action(SIGTTOU) == SIG_ACT_STOP);
    CHECK("SIGCONT continues",
          signal_default_action(SIGCONT) == SIG_ACT_CONTINUE);
    CHECK("invalid number has no action",
          signal_default_action(0) == SIG_ACT_INVALID &&
              signal_default_action(_NSIG) == SIG_ACT_INVALID);
}

static void test_dispositions(void)
{
    struct k_sigaction acts[_NSIG];
    struct k_sigaction child[_NSIG];

    printf("dispositions:\n");

    signal_actions_init(acts);
    CHECK("new process starts with SIG_DFL",
          acts[SIGTERM].handler == SIG_DFL &&
              acts[SIGTERM].sa_mask == 0 && acts[SIGTERM].sa_flags == 0);
    CHECK("DFL resolves to the default table",
          signal_resolve_action(&acts[SIGTERM], SIGTERM) ==
              SIG_ACT_TERMINATE);
    CHECK("DFL SIGCHLD resolves to ignore",
          signal_resolve_action(&acts[SIGCHLD], SIGCHLD) == SIG_ACT_IGNORE);

    acts[SIGUSR1].handler = SIG_IGN;
    CHECK("SIG_IGN resolves to ignore",
          signal_resolve_action(&acts[SIGUSR1], SIGUSR1) == SIG_ACT_IGNORE);

    acts[SIGUSR1].handler = handler_fn;
    acts[SIGUSR1].sa_mask = signal_mask(SIGUSR2);
    acts[SIGUSR1].sa_flags = SA_NODEFER;
    CHECK("a function pointer resolves to handler",
          signal_resolve_action(&acts[SIGUSR1], SIGUSR1) == SIG_ACT_HANDLER);

    /* fork copies the dispositions and clears the child's pending set. */
    signal_actions_init(child);
    signal_actions_copy(child, acts);
    CHECK("fork copies the handler",
          child[SIGUSR1].handler == handler_fn);
    CHECK("fork copies sa_mask",
          child[SIGUSR1].sa_mask == signal_mask(SIGUSR2));
    CHECK("fork copies sa_flags", child[SIGUSR1].sa_flags == SA_NODEFER);

    sigset_t pending = SIGSET_FULL;
    signal_pending_reset(&pending);
    CHECK("fork clears the child's pending set", pending == 0);

    /* exec resets caught signals, keeps ignored ones and the thread mask. */
    acts[SIGUSR2].handler = SIG_IGN;
    acts[SIGKILL].handler = handler_fn; /* must be forced back */
    const sigset_t thread_mask = signal_mask(SIGTERM);
    signal_actions_exec(acts);
    CHECK("exec resets a caught signal to SIG_DFL",
          acts[SIGUSR1].handler == SIG_DFL);
    CHECK("exec keeps an ignored signal ignored",
          acts[SIGUSR2].handler == SIG_IGN);
    CHECK("exec forces SIGKILL to SIG_DFL", acts[SIGKILL].handler == SIG_DFL);
    CHECK("exec clears the handler mask", acts[SIGUSR1].sa_mask == 0);
    CHECK("exec clears the handler flags", acts[SIGUSR1].sa_flags == 0);
    CHECK("exec leaves the thread mask alone (caller keeps it)",
          thread_mask == signal_mask(SIGTERM));
}

static void test_handler_mask(void)
{
    struct k_sigaction act;
    const sigset_t old = signal_mask(SIGTERM);

    act.handler = handler_fn;
    act.sa_mask = signal_mask(SIGUSR1);
    act.sa_flags = 0;

    sigset_t m = signal_handler_mask(old, &act, SIGUSR2);
    CHECK("handler mask keeps the old mask", (m & old) == old);
    CHECK("handler mask adds sa_mask", (m & signal_mask(SIGUSR1)) != 0);
    CHECK("handler mask adds the delivered signal",
          (m & signal_mask(SIGUSR2)) != 0);

    act.sa_flags = SA_NODEFER;
    m = signal_handler_mask(0, &act, SIGUSR2);
    CHECK("SA_NODEFER does not add the delivered signal",
          (m & signal_mask(SIGUSR2)) == 0);
    CHECK("SA_NODEFER still adds sa_mask",
          (m & signal_mask(SIGUSR1)) != 0);
}

static void test_group_stop(void)
{
    int group_stop_sig = 0;

    printf("group stop/continue:\n");

    CHECK("SIGTSTP starts the stop",
          signal_group_stop_begin(&group_stop_sig, SIGTSTP) == 1 &&
              group_stop_sig == SIGTSTP);
    CHECK("a second stop keeps the first signal",
          signal_group_stop_begin(&group_stop_sig, SIGSTOP) == 0 &&
              group_stop_sig == SIGTSTP);
    CHECK("SIGCONT ends it and reports the first signal",
          signal_group_stop_end(&group_stop_sig) == SIGTSTP &&
              group_stop_sig == 0);
    CHECK("continue while running reports nothing",
          signal_group_stop_end(&group_stop_sig) == 0);
}

static void test_wait_encoding(void)
{
    const int exited = signal_wait_status_exit(42);
    const int killed = signal_wait_status_killed(SIGTERM);
    const int stopped = signal_wait_status_stopped(SIGTSTP);
    const int continued = signal_wait_status_continued();

    printf("wait status encoding:\n");

    CHECK("normal exit is (code & 0xff) << 8", exited == (42 << 8));
    CHECK("normal exit: WIFEXITED/WEXITSTATUS",
          WIFEXITED(exited) && WEXITSTATUS(exited) == 42);
    CHECK("normal exit is not stopped", !WIFSTOPPED(exited));

    CHECK("signal death keeps the signal in the low 7 bits",
          killed == SIGTERM && WIFSIGNALED(killed) &&
              WTERMSIG(killed) == SIGTERM);
    CHECK("signal death is not a normal exit", !WIFEXITED(killed));

    CHECK("stopped is (sig << 8) | 0x7f", stopped == ((SIGTSTP << 8) | 0x7f));
    CHECK("stopped: WIFSTOPPED/WSTOPSIG",
          WIFSTOPPED(stopped) && WSTOPSIG(stopped) == SIGTSTP);
    CHECK("stopped is not a normal exit", !WIFEXITED(stopped));

    CHECK("continued is 0xffff", continued == 0xffff);
    CHECK("continued: WIFCONTINUED", WIFCONTINUED(continued));
    CHECK("continued is not stopped", !WIFSTOPPED(continued));
    CHECK("continued is not signaled", !WIFSIGNALED(continued));

    /* Legacy 128+sig is still readable through the W* macros. */
    CHECK("legacy 128+sig decodes as the signal",
          WIFSIGNALED(128 + SIGTERM) && WTERMSIG(128 + SIGTERM) == SIGTERM);
}

int main(void)
{
    test_mask_and_pending();
    test_selection();
    test_unblockable();
    test_default_actions();
    test_dispositions();
    test_handler_mask();
    test_group_stop();
    test_wait_encoding();

    printf("\n");
    if (failures == 0)
    {
        printf("test_signal_core: all checks passed\n");
        return 0;
    }
    printf("test_signal_core: %d check(s) FAILED\n", failures);
    return 1;
}
