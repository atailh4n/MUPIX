// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/proctest/proctest.c - process server and kill primitive test.
 *
 * Not part of the shipped image: scripts/run_proctest.sh builds it and
 * packs it into a throwaway initrd.  It exercises the kernel primitives
 * (kill 83, proc_list 84), the ring-3 process server in front of them and
 * the kill command.  Every check prints PASS or FAIL; the final line is
 * "proctest: PASS" or "proctest: FAIL (n)".
 */
#include <errno.h>
#include <proc_ipc.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_failed;

static void check(const char *name, int ok)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok)
        g_failed++;
}

/*
 * wait() is process-oriented and returns ANY exited child, so a plain wait
 * for one pid can consume another child's status.  Remember statuses that
 * arrive out of order and hand them back when their pid is asked for.
 */
#define SAVED_MAX 16
static int wait_for(int pid, int *status)
{
    static int saved_pid[SAVED_MAX];
    static int saved_status[SAVED_MAX];
    static int nsaved;

    for (int i = 0; i < nsaved; i++) {
        if (saved_pid[i] != pid)
            continue;
        if (status)
            *status = saved_status[i];
        saved_pid[i] = saved_pid[nsaved - 1];
        saved_status[i] = saved_status[nsaved - 1];
        nsaved--;
        return pid;
    }

    for (;;) {
        int st = 0;
        int r = wait(&st);

        if (r < 0)
            return -1;
        if (r == pid) {
            if (status)
                *status = st;
            return r;
        }
        if (nsaved < SAVED_MAX) {
            saved_pid[nsaved] = r;
            saved_status[nsaved] = st;
            nsaved++;
        }
    }
}

/* 1 when @pid is in the server's list, 0 when not, -1 on error. */
static int list_has_pid(int pid)
{
    mupix_proc_info_t rows[PROC_IPC_MAX_ENTRIES];
    int n = proc_list_client(rows, PROC_IPC_MAX_ENTRIES);

    if (n < 0)
        return -1;
    for (int i = 0; i < n; i++)
        if (rows[i].pid == pid || rows[i].tid == pid)
            return 1;
    return 0;
}

static int find_tid(const mupix_proc_info_t *rows, int n, int tid)
{
    for (int i = 0; i < n; i++)
        if (rows[i].tid == tid)
            return i;
    return -1;
}

/*
 * Fork a sleeping child, kill it with the kill command (so the CLI, the
 * server and the kernel primitive are all on the path), then check the
 * parent's wait status and that the child vanished from the process list.
 */
static void test_kill_term(void)
{
    int child = fork();
    int st;

    if (child == 0) {
        sleep(500);
        exit(7);
    }
    if (child < 0) {
        check("fork a sleeping child", 0);
        return;
    }
    sleep(1); /* let it block in sleep */

    int killer = fork();
    if (killer == 0) {
        char pidbuf[16];
        char *args[] = { (char *)"kill", (char *)"-15", pidbuf, 0 };

        itoa(child, pidbuf);
        execve(sizeof(void *) == 4 ? "kill" : "/kill", args, 0);
        exit(127);
    }
    if (killer < 0) {
        check("fork the kill command", 0);
        kill(child, 15);
        wait_for(child, &st);
        return;
    }

    st = -1;
    wait_for(killer, &st);
    check("kill -15 command exits 0", st == 0);

    st = -1;
    check("killed child reaped by wait", wait_for(child, &st) == child);
    check("killed child status is 128+15", st == 128 + 15);
    check("killed child is gone from the process list",
          list_has_pid(child) == 0);
}

/*
 * sig 0 probes a process without touching it.
 *
 * The live child is killed (and reaped) instead of being waited on while it
 * sleeps: the baseline scheduler hangs when a parent polls wait() for a
 * child that is in a timer sleep, and this test is about kill, not about
 * that pre-existing bug.  The kill wake-up path is the one under test.
 */
static void test_kill_probe(void)
{
    int live = fork();
    int st = -1;

    if (live == 0) {
        sleep(500);
        exit(0);
    }
    if (live < 0) {
        check("fork a live child", 0);
        return;
    }

    check("kill -0 on a live process succeeds", proc_kill_client(live, 0) == 0);

    check("kill -15 through the server succeeds",
          proc_kill_client(live, 15) == 0);
    wait_for(live, &st);

    errno = 0;
    check("kill -0 on a dead pid fails with ESRCH",
          proc_kill_client(live, 0) < 0 && errno == ESRCH);
}

/* A non-root process must not be able to signal a root-owned one. */
static void test_kill_permission(void)
{
    const int parent = getpid();
    int kid = fork();
    int st = -1;

    if (kid == 0) {
        if (setuid(1000) < 0)
            exit(98);

        errno = 0;
        /* The kernel primitive, not the server: procsrv runs as root and
         * acts with its own credentials (documented in proc_ipc.h). */
        if (kill(parent, 15) < 0 && errno == EPERM)
            exit(0);
        exit(1);
    }
    if (kid < 0) {
        check("fork a setuid(1000) child", 0);
        return;
    }

    wait_for(kid, &st);
    check("non-root child cannot kill its root parent (EPERM)", st == 0);
    check("the root parent survived the attempt", getpid() == parent);
}

/* PID 1 (the boot CPU's idle task) and user-space init cannot be killed. */
static void test_pid1(void)
{
    errno = 0;
    check("kill pid 1 is refused (EPERM)",
          kill(1, 15) < 0 && errno == EPERM);
}

static void test_init_protected(void)
{
    mupix_proc_info_t rows[PROC_IPC_MAX_ENTRIES];
    int n = proc_list_client(rows, PROC_IPC_MAX_ENTRIES);
    int init = -1;

    if (n >= 0) {
        for (int i = 0; i < n; i++) {
            if (rows[i].pid == rows[i].tid &&
                strcmp(rows[i].comm, "shell") == 0) {
                init = rows[i].pid;
                break;
            }
        }
    }

    check("find init (the shell exec'd by init)", init > 0);
    if (init > 0) {
        errno = 0;
        check("kill init is refused (EPERM)",
              kill(init, 15) < 0 && errno == EPERM);
    }
}

/* The server's snapshot must agree with the kernel's own proc_list. */
static void test_proc_list_matches(void)
{
    mupix_proc_info_t srv[PROC_IPC_MAX_ENTRIES];
    mupix_proc_info_t krn[PROC_IPC_MAX_ENTRIES];
    const int me_tid = gettid();
    const int me_pid = getpid();
    int ns = proc_list_client(srv, PROC_IPC_MAX_ENTRIES);
    int nk = proc_list(krn, PROC_IPC_MAX_ENTRIES);
    int i, j;
    int mismatches = 0;

    check("server PROCLIST returns rows", ns > 0);
    check("kernel proc_list returns rows", nk > 0);

    i = ns > 0 ? find_tid(srv, ns, me_tid) : -1;
    j = nk > 0 ? find_tid(krn, nk, me_tid) : -1;
    check("server and kernel agree on this thread",
          i >= 0 && j >= 0 && srv[i].pid == me_pid && krn[j].pid == me_pid &&
              srv[i].uid == (uint32_t)getuid() && krn[j].uid == (uint32_t)getuid() &&
              strcmp(srv[i].comm, krn[j].comm) == 0);

    /* Compare every thread the kernel snapshot has: if the server saw it
     * too, the identity fields must match (state may change between the
     * two calls; a thread that exited in between is simply absent). */
    for (j = 0; j < nk; j++) {
        i = find_tid(srv, ns, krn[j].tid);
        if (i < 0)
            continue;
        if (srv[i].pid != krn[j].pid || srv[i].uid != krn[j].uid ||
            strcmp(srv[i].comm, krn[j].comm) != 0)
            mismatches++;
    }
    check("server snapshot matches the kernel snapshot", mismatches == 0);

    /* PROCINFO reports this process; a reaped pid is ESRCH. */
    {
        uint32_t state = 0xffffffffu;
        uint32_t uid = 0xffffffffu;

        check("PROCINFO reports this process",
              proc_info_client(me_pid, &state, &uid) == 0 &&
                  uid == (uint32_t)getuid() && state <= PROC_STATE_ZOMBIE);

        errno = 0;
        check("PROCINFO on a dead pid fails with ESRCH",
              proc_info_client(0x7ffffff0, &state, &uid) < 0 &&
                  errno == ESRCH);
    }
}

int main(void)
{
    printf("proctest: process server and kill primitive\n");

    if (!proc_ipc_available()) {
        printf("FAIL: process server not reachable (/services/proc)\n");
        return 1;
    }

    test_kill_term();
    test_kill_probe();
    test_kill_permission();
    test_pid1();
    test_init_protected();
    test_proc_list_matches();

    if (g_failed)
        printf("proctest: FAIL (%d)\n", g_failed);
    else
        printf("proctest: PASS\n");
    return g_failed ? 1 : 0;
}
