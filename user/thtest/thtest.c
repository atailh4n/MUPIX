// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/thtest - threads and clone(2) test
 *
 * Exercises the TH1 process/thread split through the public syscalls:
 *
 *   - clone(CLONE_THREAD) shares memory and the descriptor table,
 *   - every thread has its own stack and its own tid (same pid),
 *   - threads run concurrently on several CPUs (getcpu, -smp 4),
 *   - exiting one thread leaves the others running,
 *   - exit_group terminates the whole process,
 *   - the child tid word is cleared at thread exit (join readiness),
 *   - TLS through tp on riscv64 and FS base on amd64,
 *   - fork from a multithreaded process yields a single-threaded child,
 *   - exec from a thread replaces the process (run last).
 *
 * Prints one PASS/FAIL line per check.  Run as `thtest smp` to require
 * threads to be observed on more than one CPU (the i386 -smp 4 run).
 */
#include <errno.h>
#include <stdint.h>
#include <unistd.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define MAX_SPAWNS 32
#define THREAD_STACK_SIZE 16384

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static int passes;
static int failures;

static void check(const char *name, int ok)
{
    if (ok)
    {
        passes++;
        write(1, "PASS ", 5);
    }
    else
    {
        failures++;
        write(1, "FAIL ", 5);
    }
    write(1, name, (int)strlen(name));
    write(1, "\n", 1);
}

static void say(const char *text)
{
    write(1, text, (int)strlen(text));
}

static void thread_yield(void)
{
    syscall(3, 0, 0, 0); /* yield */
}

/* Spin (yielding) until *p == value or the budget is exhausted. */
static int wait_value(volatile int *p, int value, int budget)
{
    while (*p != value && budget-- > 0)
        thread_yield();
    return *p == value;
}

static uint8_t thread_stacks[MAX_SPAWNS][THREAD_STACK_SIZE]
    __attribute__((aligned(16)));
static int next_stack;

static uintptr_t alloc_stack(void)
{
    if (next_stack >= MAX_SPAWNS)
        return 0;
    return (uintptr_t)(thread_stacks[next_stack++] + THREAD_STACK_SIZE);
}

static int spawn_thread(void (*fn)(void *), void *arg, uintptr_t tls,
                        int *ptid, int *ctid, uintptr_t extra)
{
    return mupix_thread_start(fn, arg, alloc_stack(), tls, ptid, ctid, extra);
}

/* ------------------------------------------------------------------ */
/* 1. threads share memory                                             */
/* ------------------------------------------------------------------ */

static volatile int t1_shared;
static volatile int t1_child_saw_parent;

static void t1_child(void *arg)
{
    (void)arg;
    t1_child_saw_parent = (t1_shared == 7);
    t1_shared = 42;
    exit(0);
}

static void test_shared_memory(void)
{
    int tid;

    t1_shared = 7;
    tid = spawn_thread(t1_child, 0, 0, 0, 0, 0);
    if (tid <= 0)
    {
        check("thread create (shared memory)", 0);
        return;
    }
    check("thread create (shared memory)", 1);
    wait_value(&t1_shared, 42, 200000);
    check("child sees the parent's write", t1_child_saw_parent == 1);
    check("parent sees the child's write", t1_shared == 42);
}

/* ------------------------------------------------------------------ */
/* 2. threads have separate stacks                                     */
/* ------------------------------------------------------------------ */

static volatile uintptr_t t2_child_stack;
static volatile int t2_child_done;

static uintptr_t g_recursive_probe;

/* Descend @depth frames and record the address of the deepest local. */
static void recurse(int depth)
{
    volatile char buf[128];

    buf[0] = (char)depth;
    if (depth == 0)
    {
        g_recursive_probe = (uintptr_t)&buf[0];
        return;
    }
    recurse(depth - 1);
    /* Touch the frame after the recursion so it stays live. */
    buf[1] = (char)(buf[0] + 1);
}

static void t2_child(void *arg)
{
    (void)arg;
    recurse(8);
    t2_child_stack = g_recursive_probe;
    t2_child_done = 1;
    exit(0);
}

static void test_separate_stacks(void)
{
    volatile char parent_local = 0;
    const uintptr_t stack_top = alloc_stack();
    const uintptr_t before = stack_top - THREAD_STACK_SIZE;
    int tid;

    t2_child_done = 0;
    tid = mupix_thread_start(t2_child, 0, stack_top, 0, 0, 0, 0);
    if (tid <= 0)
    {
        check("thread create (separate stacks)", 0);
        return;
    }
    check("thread create (separate stacks)", 1);
    wait_value(&t2_child_done, 1, 200000);

    check("child ran on its own stack",
          t2_child_stack >= before && t2_child_stack < stack_top);
    check("parent stack is outside the child's stack",
          (uintptr_t)&parent_local < before ||
          (uintptr_t)&parent_local >= stack_top);
    check("stack pointers differ",
          (uintptr_t)&parent_local != t2_child_stack);
}

/* ------------------------------------------------------------------ */
/* 3. gettid differs, getpid is shared                                  */
/* ------------------------------------------------------------------ */

static volatile int t3_tid;
static volatile int t3_pid;

static void t3_child(void *arg)
{
    (void)arg;
    t3_pid = getpid();
    __atomic_store_n(&t3_tid, gettid(), __ATOMIC_RELEASE);
    exit(0);
}

static void test_tids(void)
{
    const int parent_tid = gettid();
    const int parent_pid = getpid();

    t3_tid = 0;
    t3_pid = 0;
    if (spawn_thread(t3_child, 0, 0, 0, 0, 0) <= 0)
    {
        check("thread create (tids)", 0);
        return;
    }
    int tid = 0;
    for (int budget = 0; budget < 200000; budget++)
    {
        tid = __atomic_load_n(&t3_tid, __ATOMIC_ACQUIRE);
        if (tid)
            break;
        thread_yield();
    }

    check("gettid() differs between threads", tid != 0 && tid != parent_tid);
    check("getpid() is equal between threads", tid && t3_pid == parent_pid);
}

/* ------------------------------------------------------------------ */
/* 4. threads run concurrently on several CPUs                          */
/* ------------------------------------------------------------------ */

#define SPINNERS 3

static volatile int t4_stop;
static volatile int t4_cpu[SPINNERS];

static void t4_spinner(void *arg)
{
    const int i = (int)(uintptr_t)arg;

    while (!__atomic_load_n(&t4_stop, __ATOMIC_RELAXED))
        __atomic_store_n(&t4_cpu[i], getcpu(), __ATOMIC_RELAXED);
    exit(0);
}

static void test_smp(int require_multiple)
{
    int seen[SPINNERS + 1];
    int nseen = 0;
    int sampled[SPINNERS];
    int all = 0;
    const int self = getcpu();

    t4_stop = 0;
    for (int i = 0; i < SPINNERS; i++)
    {
        t4_cpu[i] = -1;
        if (spawn_thread(t4_spinner, (void *)(uintptr_t)i, 0, 0, 0, 0) <= 0)
        {
            check("thread create (smp)", 0);
            __atomic_store_n(&t4_stop, 1, __ATOMIC_RELAXED);
            return;
        }
    }
    check("thread create (smp)", 1);

    /*
     * Let the spinners run on other CPUs for a while, then sample their
     * CPU indices before stopping them.
     */
    for (int budget = 0; budget < 50000; budget++)
    {
        all = 1;

        for (int i = 0; i < SPINNERS; i++)
        {
            sampled[i] = __atomic_load_n(&t4_cpu[i], __ATOMIC_RELAXED);
            if (sampled[i] < 0)
                all = 0;
        }
        if (all)
            break;
        thread_yield();
    }

    seen[nseen++] = self;
    for (int i = 0; i < SPINNERS; i++)
    {
        int found = 0;

        for (int j = 0; j < nseen; j++)
            if (seen[j] == sampled[i])
                found = 1;
        if (!found)
            seen[nseen++] = sampled[i];
    }
    /* exit() flushes process-wide stdio. Print before letting workers exit. */
    printf("INFO smp: main cpu=%d spinner cpus=%d %d %d (%d distinct)\n",
           self, sampled[0], sampled[1], sampled[2], nseen);
    __atomic_store_n(&t4_stop, 1, __ATOMIC_RELAXED);

    if (require_multiple)
        check("threads observed on more than one CPU", all && nseen > 1);
    else
        check("threads ran (CPU indices printed)", all);
}

/* ------------------------------------------------------------------ */
/* 5. thread exit / exit_group                                         */
/* ------------------------------------------------------------------ */

static volatile int t5_sleeper_done;

static void t5_sleeper(void *arg)
{
    (void)arg;
    sleep(3);
    t5_sleeper_done = 1;
    exit(0);
}

static void t5_exiter(void *arg)
{
    (void)arg;
    exit(0);
}

static void test_thread_exit(void)
{
    t5_sleeper_done = 0;
    if (spawn_thread(t5_exiter, 0, 0, 0, 0, 0) <= 0 ||
        spawn_thread(t5_sleeper, 0, 0, 0, 0, 0) <= 0)
    {
        check("thread create (exit)", 0);
        return;
    }
    check("thread create (exit)", 1);
    check("one thread exiting leaves the others running",
          wait_value(&t5_sleeper_done, 1, 500000));
}

static volatile int t5_group_spinner_started;

static void t5_group_spinner(void *arg)
{
    (void)arg;
    t5_group_spinner_started = 1;
    for (;;)
        thread_yield();
}

/* A NON-leader thread terminates the group: the leader is killed too and
 * the parent still collects the process with this status. */
static void t5_group_exiter(void *arg)
{
    (void)arg;
    while (!t5_group_spinner_started)
        thread_yield();
    exit_group(7);
}

static void test_exit_group(void)
{
    const int pid = fork();

    if (pid == 0)
    {
        if (spawn_thread(t5_group_spinner, 0, 0, 0, 0, 0) <= 0)
            exit_group(9);
        if (spawn_thread(t5_group_exiter, 0, 0, 0, 0, 0) <= 0)
            exit_group(9);
        for (;;)
            thread_yield();
    }

    if (pid < 0)
    {
        check("exit_group terminates the process", 0);
        return;
    }

    int status = -1;
    const int reaped = wait(&status);

    check("exit_group terminates the process",
          reaped == pid && status == 7);
}

/* ------------------------------------------------------------------ */
/* 6. TLS through tp or FS base                                         */
/* ------------------------------------------------------------------ */

#if defined(__riscv) || defined(__x86_64__)
static uintptr_t read_tp(void)
{
    uintptr_t tp;

#if defined(__x86_64__)
    /* The first word at FS base points back to the thread's TLS block. */
    __asm__ volatile("movq %%fs:0, %0" : "=r"(tp) : : "memory");
#else
    __asm__ volatile("mv %0, tp" : "=r"(tp));
#endif
    return tp;
}

static uintptr_t tls_area[2][17];
static volatile uintptr_t t6_tp[2];
static volatile int t6_magic[2];

static void t6_child(void *arg)
{
    const int i = (int)(uintptr_t)arg;
    volatile int *slot = (int *)(read_tp() - sizeof(int));

    *slot = 0x6000 + i;
    thread_yield();
    t6_magic[i] = *(volatile int *)(read_tp() - sizeof(int));
    __atomic_store_n(&t6_tp[i], read_tp(), __ATOMIC_RELEASE);
    exit(0);
}

static void test_tls(void)
{
    uintptr_t tp[2];

    for (int i = 0; i < 2; i++)
    {
        tp[i] = (uintptr_t)(tls_area[i] + 16);
        tls_area[i][16] = tp[i];
        t6_tp[i] = 0;
        t6_magic[i] = 0;
        if (spawn_thread(t6_child, (void *)(uintptr_t)i, tp[i], 0, 0, 0) <= 0)
        {
            check("thread create (tls)", 0);
            return;
        }
    }
    check("thread create (tls)", 1);

    for (int budget = 0; budget < 200000; budget++)
    {
        if (__atomic_load_n(&t6_tp[0], __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&t6_tp[1], __ATOMIC_ACQUIRE))
            break;
        thread_yield();
    }

    check("CLONE_SETTLS gives each thread its own tp",
          t6_tp[0] == tp[0] && t6_tp[1] == tp[1] && t6_tp[0] != t6_tp[1]);
    check("each thread reads its own tp-relative variable",
          t6_magic[0] == 0x6000 && t6_magic[1] == 0x6001);
}
#endif

/* ------------------------------------------------------------------ */
/* 7. fork from a multithreaded process                                 */
/* ------------------------------------------------------------------ */

static volatile int t7_shared;
static volatile int t7_done;
static volatile int t7_status;

static void t7_forker(void *arg)
{
    (void)arg;

    const int pid = fork();

    if (pid == 0)
    {
        /* The child is a fresh single-threaded process. */
        int ok = (gettid() == getpid());
        ok = ok && (t7_shared == 1234);
        t7_shared = 99; /* private copy: must not reach the parent */
        exit(ok ? 33 : 34);
    }

    int status = -1;

    if (pid > 0 && wait(&status) == pid)
        t7_status = status;
    t7_done = 1;
    exit(0);
}

static void test_fork_from_thread(void)
{
    t7_shared = 1234;
    t7_done = 0;
    t7_status = -1;

    if (spawn_thread(t7_forker, 0, 0, 0, 0, 0) <= 0)
    {
        check("thread create (fork)", 0);
        return;
    }
    check("thread create (fork)", 1);

    wait_value(&t7_done, 1, 500000);
    check("fork from a thread creates a single-threaded child",
          t7_status == 33);
    check("the forked child has a private address space", t7_shared == 1234);
}

/* ------------------------------------------------------------------ */
/* 8. child tid bookkeeping (join readiness) and exec from a thread    */
/* ------------------------------------------------------------------ */

static volatile int t8_go;

static void t8_child(void *arg)
{
    (void)arg;
    while (!t8_go)
        thread_yield();
    /* Returning through libc must exit this thread and clear its TID. */
}

static void test_cleartid(void)
{
    int ptid_word = 0;
    int ctid_word = 0;
    int tid;

    /*
     * Two words: the parent-set tid is never cleared, the child-clear tid
     * is zeroed by the child at exit (the race-free join protocol).
     */
    tid = spawn_thread(t8_child, 0, 0, &ptid_word, &ctid_word,
                       CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID);
    if (tid <= 0)
    {
        check("thread create (cleartid)", 0);
        return;
    }
    check("thread create (cleartid)", 1);
    check("CLONE_PARENT_SETTID writes the child tid", ptid_word == tid);

    /* A pthread would store its tid in the clear-child-tid word, then exit. */
    t8_go = 0;
    ctid_word = tid;
    t8_go = 1;

    for (int budget = 0; budget < 200000 && ctid_word != 0; budget++)
        thread_yield();

    /* The futex-wake half of the protocol is covered by user/futextest. */
    check("CLONE_CHILD_CLEARTID zeroes the tid at thread exit",
          ctid_word == 0);
}

static void t8_exec(void *arg)
{
    (void)arg;

    char *argv[] = { (char *)"thtest", (char *)"exec-after", 0 };

    execve("thtest", argv, 0);

    /* Only reached if exec failed. */
    say("FAIL exec from thread (execve failed)\n");
    exit(1);
}

/*
 * exec from a thread: fork a child, make it multithreaded and let a
 * non-leader thread exec.  The leader's zombie stays as the process
 * identity; the exec'd image runs in the calling thread and its exit
 * status reaches us through wait().
 */
static void test_exec_from_thread(void)
{
    const int pid = fork();

    if (pid == 0)
    {
        if (spawn_thread(t8_exec, 0, 0, 0, 0, 0) <= 0)
            exit(1);

        /* Retired by the exec. */
        for (;;)
            thread_yield();
    }

    if (pid < 0)
    {
        check("exec from a thread replaces the process", 0);
        return;
    }

    int status = -1;
    const int reaped = wait(&status);

    check("exec from a thread replaces the process",
          reaped == pid && status == 0);
}

/*
 * Per-thread errno isolation: two threads concurrently provoke distinct
 * syscall errors (ENOENT vs EBADF) while yielding; neither may observe the
 * other's errno.
 */
static volatile int t_errno_done[2];
static volatile int t_errno_ok[2];

static void t_errno_worker(void *arg)
{
    const int which = (int)(uintptr_t)arg;
    int ok = 1;

    for (int i = 0; i < 120; i++)
    {
        if (which == 0)
        {
            if (open("/nonexistent-thtest-path", 0) != -1 || errno != ENOENT)
            {
                ok = 0;
                break;
            }
            thread_yield();
            if (errno != ENOENT)
            {
                ok = 0;
                break;
            }
        }
        else
        {
            if (close(999) != -1 || errno != EBADF)
            {
                ok = 0;
                break;
            }
            thread_yield();
            if (errno != EBADF)
            {
                ok = 0;
                break;
            }
        }
    }

    t_errno_ok[which] = ok;
    __atomic_store_n(&t_errno_done[which], 1, __ATOMIC_RELEASE);
    exit(0);
}

static void test_errno_per_thread(void)
{
    t_errno_done[0] = t_errno_done[1] = 0;
    t_errno_ok[0] = t_errno_ok[1] = 0;

    const int a = spawn_thread(t_errno_worker, (void *)0, 0, 0, 0, 0);
    const int b = spawn_thread(t_errno_worker, (void *)1, 0, 0, 0, 0);
    check("spawn errno isolation threads", a > 0 && b > 0);
    if (a <= 0 || b <= 0)
        return;

    for (int budget = 0; budget < 400000; budget++)
    {
        if (__atomic_load_n(&t_errno_done[0], __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&t_errno_done[1], __ATOMIC_ACQUIRE))
            break;
        thread_yield();
    }

    check("errno is isolated per thread", t_errno_ok[0] && t_errno_ok[1]);
}

/*
 * Concurrent mprotect + copy_from_user stress: worker toggles a shared page
 * between PROT_NONE and PROT_READ|PROT_WRITE while the leader repeatedly
 * writes from that page into a pipe. Every write must either copy the bytes
 * or fail cleanly with EFAULT.
 */
static char *volatile t_mp_page;
static volatile int t_mp_stop;
static volatile int t_mp_done;
static volatile int t_mp_err;

static void t_mprotect_toggler(void *arg)
{
    (void)arg;
    char *p = t_mp_page;

    while (!__atomic_load_n(&t_mp_stop, __ATOMIC_ACQUIRE))
    {
        if (mprotect(p, 4096, PROT_NONE) != 0)
        {
            t_mp_err = 1;
            break;
        }
        thread_yield();
        if (mprotect(p, 4096, PROT_READ | PROT_WRITE) != 0)
        {
            t_mp_err = 1;
            break;
        }
        thread_yield();
    }
    (void)mprotect(p, 4096, PROT_READ | PROT_WRITE);
    __atomic_store_n(&t_mp_done, 1, __ATOMIC_RELEASE);
    exit(0);
}

static void test_concurrent_mprotect_usercopy(void)
{
    int fds[2];
    char drain[64];
    if (pipe2(fds, 0) != 0)
    {
        check("concurrent mprotect + usercopy setup", 0);
        return;
    }
    char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED)
    {
        close(fds[0]);
        close(fds[1]);
        check("concurrent mprotect + usercopy setup", 0);
        return;
    }
    memset(p, 'M', 64);

    t_mp_page = p;
    t_mp_stop = 0;
    t_mp_done = 0;
    t_mp_err = 0;

    const int tid = spawn_thread(t_mprotect_toggler, NULL, 0, 0, 0, 0);
    int ok = (tid > 0);
    if (ok)
    {
        for (int i = 0; i < 200; i++)
        {
            const int rc = write(fds[1], p, 64);
            if (rc == 64)
            {
                if (read(fds[0], drain, 64) != 64)
                {
                    ok = 0;
                    break;
                }
            }
            else if (!(rc == -1 && errno == EFAULT))
            {
                ok = 0;
                break;
            }
            if ((i & 7) == 0)
                thread_yield();
        }
        __atomic_store_n(&t_mp_stop, 1, __ATOMIC_RELEASE);
        for (int budget = 0; budget < 400000; budget++)
        {
            if (__atomic_load_n(&t_mp_done, __ATOMIC_ACQUIRE))
                break;
            thread_yield();
        }
        if (!t_mp_done || t_mp_err)
            ok = 0;
    }

    (void)munmap(p, 4096);
    close(fds[0]);
    close(fds[1]);
    check("concurrent mprotect + usercopy stays fault-safe", ok);
}

/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "exec-after") == 0)
    {
        /* The exec'd image: the parent verifies our exit status. */
        say("INFO exec-after image is running\n");
        return 0;
    }

    const int require_smp = argc > 1 && strcmp(argv[1], "smp") == 0;

    printf("thtest: pid=%d tid=%d cpu=%d\n", getpid(), gettid(), getcpu());

    test_shared_memory();
    test_separate_stacks();
    test_tids();
    test_smp(require_smp);
    test_thread_exit();
    test_exit_group();
#if defined(__riscv) || defined(__x86_64__)
    test_tls();
#else
    say("SKIP TLS through tp (i386 uses %gs: see tlstest)\n");
#endif
    test_fork_from_thread();
    test_cleartid();
    test_errno_per_thread();
    test_concurrent_mprotect_usercopy();
    test_exec_from_thread();

    printf("thtest: %d passed, %d failed\n", passes, failures);
    if (failures)
    {
        say("THTEST RESULT: FAIL\n");
        return 1;
    }
    say("THTEST RESULT: PASS\n");
    return 0;
}
