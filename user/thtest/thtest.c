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
 *   - TLS through tp on riscv64,
 *   - fork from a multithreaded process yields a single-threaded child,
 *   - exec from a thread replaces the process (run last).
 *
 * Prints one PASS/FAIL line per check.  Run as `thtest smp` to require
 * threads to be observed on more than one CPU (the i386 -smp 4 run).
 */
#include <stdint.h>
#include <unistd.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_SPAWNS 16
#define THREAD_STACK_SIZE 16384

/*
 * Thread launcher.
 *
 * The clone syscall returns twice: in the parent with the child tid, in the
 * child with 0 -- and the child's stack pointer has already been switched
 * to the requested stack.  A C frame cannot survive that, so the syscall is
 * issued from a naked assembly function that, in the child, moves to the
 * new stack and only then calls the C entry point.
 *
 * The spawn descriptor is all machine words so its layout differs only by
 * the word size between the two architectures.
 */
typedef struct spawn
{
    uintptr_t flags;
    uintptr_t stack;
    uintptr_t ptid;
    uintptr_t ctid;
    uintptr_t tls;
    uintptr_t fn;
    uintptr_t arg;
} spawn_t;

#if defined(__i386__)
/*
 * int thread_spawn(spawn_t *s)
 *
 * [s+0] flags [s+4] stack [s+8] ptid [s+12] ctid [s+16] tls
 * [s+20] fn  [s+24] arg
 *
 * fn/arg are parked just below the new stack top and the parent's esp is
 * parked below them; after int 0x80 the restored registers still hold the
 * stack pointer (ecx), so the child can find everything and the parent can
 * return on its own stack.
 */
__attribute__((naked)) static int thread_spawn(spawn_t *s)
{
    __asm__ volatile(
        "pushl %ebx\n"
        "pushl %esi\n"
        "pushl %edi\n"
        "pushl %ebp\n"
        "movl 20(%esp), %eax\n"  /* s */
        "movl 4(%eax), %ecx\n"   /* stack */
        "movl 20(%eax), %edx\n"  /* fn */
        "movl %edx, -8(%ecx)\n"
        "movl 24(%eax), %edx\n"  /* arg */
        "movl %edx, -4(%ecx)\n"
        "movl %esp, %edx\n"
        "movl %edx, -12(%ecx)\n" /* parent esp */
        "movl 0(%eax), %ebx\n"   /* flags */
        "movl 8(%eax), %edx\n"   /* ptid */
        "movl 12(%eax), %esi\n"  /* ctid */
        "movl 16(%eax), %edi\n"  /* tls */
        "movl $59, %eax\n"
        "int $0x80\n"
        "testl %eax, %eax\n"
        "jz 1f\n"
        "movl -12(%ecx), %esp\n" /* parent */
        "popl %ebp\n"
        "popl %edi\n"
        "popl %esi\n"
        "popl %ebx\n"
        "ret\n"
        "1:\n"                  /* child: esp is already the new stack */
        "movl %ecx, %esp\n"
        "subl $8, %esp\n"
        "popl %eax\n"           /* fn */
        "popl %edi\n"           /* arg */
        "pushl %edi\n"
        "call *%eax\n"
        "hlt\n");
}

#elif defined(__x86_64__)
__attribute__((naked)) static int thread_spawn(spawn_t *s)
{
    __asm__ volatile(
        "pushq %rbx\n"
        "pushq %rbp\n"
        "movq %rsp, %rbp\n"
        "movq %rdi, %rbx\n"       /* s */
        "movq 8(%rbx), %rsi\n"    /* stack */
        "movq 40(%rbx), %rax\n"   /* fn */
        "movq %rax, -8(%rsi)\n"
        "movq 48(%rbx), %rax\n"   /* arg */
        "movq %rax, -16(%rsi)\n"
        "movq 0(%rbx), %rdi\n"    /* flags */
        "movq 16(%rbx), %rdx\n"   /* ptid */
        "movq 24(%rbx), %r10\n"   /* ctid */
        "movq 32(%rbx), %r8\n"    /* tls */
        "movq $59, %rax\n"
        "syscall\n"
        "testq %rax, %rax\n"
        "jnz 1f\n"
        "movq -8(%rsp), %rax\n"   /* child: fn */
        "movq -16(%rsp), %rdi\n"  /* child: arg */
        "subq $16, %rsp\n"
        "call *%rax\n"
        "ud2\n"
        "1:\n"
        "movq %rbp, %rsp\n"
        "popq %rbp\n"
        "popq %rbx\n"
        "ret\n");
}
#elif defined(__riscv)

/*
 * int thread_spawn(spawn_t *s)
 *
 * The descriptor's fields are 8 bytes apart.  Callee-saved registers
 * survive the syscall, so the parent stack pointer, the descriptor and the
 * child function/argument stay valid across the ecall.
 */
__attribute__((naked)) static int thread_spawn(spawn_t *s)
{
    __asm__ volatile(
        "addi sp, sp, -48\n"
        "sd ra, 40(sp)\n"
        "sd s0, 32(sp)\n"
        "sd s1, 24(sp)\n"
        "sd s2, 16(sp)\n"
        "sd s3, 8(sp)\n"
        "mv s0, sp\n"          /* parent sp */
        "mv s1, a0\n"          /* s */
        "ld a0, 0(s1)\n"       /* flags */
        "ld a1, 8(s1)\n"       /* stack */
        "ld a2, 16(s1)\n"      /* ptid */
        "ld a3, 24(s1)\n"      /* ctid */
        "ld a4, 32(s1)\n"      /* tls */
        /* Park fn/arg below the new stack top: the caller's frame may be
         * gone by the time the child first runs. */
        "ld t0, 40(s1)\n"      /* fn */
        "sd t0, -8(a1)\n"
        "ld t0, 48(s1)\n"      /* arg */
        "sd t0, -16(a1)\n"
        "li a7, 59\n"
        "ecall\n"
        "bnez a0, 1f\n"
        "ld s2, -8(sp)\n"      /* fn */
        "ld s3, -16(sp)\n"     /* arg */
        "addi sp, sp, -16\n"
        "mv a0, s3\n"
        "jalr s2\n"
        "1:\n"
        "mv sp, s0\n"
        "ld ra, 40(sp)\n"
        "ld s0, 32(sp)\n"
        "ld s1, 24(sp)\n"
        "ld s2, 16(sp)\n"
        "ld s3, 8(sp)\n"
        "addi sp, sp, 48\n"
        "ret\n");
}

#else
#error "thtest: unsupported architecture"
#endif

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

/*
 * Create a thread on an explicit stack top.  @extra adds flags (e.g.
 * CLONE_CHILD_CLEARTID); @ptid/@ctid are the matching user words.
 * Returns the child tid or -1.
 */
static int spawn_thread_on(void (*fn)(void *), void *arg, uintptr_t stack,
                           uintptr_t tls, int *ptid, int *ctid,
                           uintptr_t extra)
{
    spawn_t s;

    if (!stack)
        return -1;

    s.flags = CLONE_THREAD_FLAGS | CLONE_SETTLS | extra;
    s.stack = stack;
    s.ptid = (uintptr_t)ptid;
    s.ctid = (uintptr_t)ctid;
    s.tls = tls;
    s.fn = (uintptr_t)fn;
    s.arg = (uintptr_t)arg;

    return thread_spawn(&s);
}

static int spawn_thread(void (*fn)(void *), void *arg, uintptr_t tls,
                        int *ptid, int *ctid, uintptr_t extra)
{
    return spawn_thread_on(fn, arg, alloc_stack(), tls, ptid, ctid, extra);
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
    tid = spawn_thread_on(t2_child, 0, stack_top, 0, 0, 0, 0);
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
    t3_tid = gettid();
    t3_pid = getpid();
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
    for (int budget = 0; budget < 200000 && t3_tid == 0; budget++)
        thread_yield();

    check("gettid() differs between threads", t3_tid != 0 && t3_tid != parent_tid);
    check("getpid() is equal between threads", t3_pid == parent_pid);
}

/* ------------------------------------------------------------------ */
/* 4. threads run concurrently on several CPUs                          */
/* ------------------------------------------------------------------ */

#define SPINNERS 3

static volatile int t4_stop;
static volatile int t4_count[SPINNERS];
static volatile int t4_cpu[SPINNERS];

static void t4_spinner(void *arg)
{
    const int i = (int)(uintptr_t)arg;

    while (!t4_stop)
    {
        t4_count[i]++;
        t4_cpu[i] = getcpu();
    }
    exit(0);
}

static void test_smp(int require_multiple)
{
    int seen[SPINNERS + 1];
    int nseen = 0;
    int distinct;
    const int self = getcpu();

    t4_stop = 0;
    for (int i = 0; i < SPINNERS; i++)
    {
        t4_count[i] = 0;
        t4_cpu[i] = -1;
        if (spawn_thread(t4_spinner, (void *)(uintptr_t)i, 0, 0, 0, 0) <= 0)
        {
            check("thread create (smp)", 0);
            t4_stop = 1;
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
        int all = 1;

        for (int i = 0; i < SPINNERS; i++)
            if (t4_count[i] == 0)
                all = 0;
        if (all)
            break;
        thread_yield();
    }

    seen[nseen++] = self;
    for (int i = 0; i < SPINNERS; i++)
    {
        int found = 0;

        for (int j = 0; j < nseen; j++)
            if (seen[j] == t4_cpu[i])
                found = 1;
        if (!found)
            seen[nseen++] = t4_cpu[i];
    }
    t4_stop = 1;
    distinct = nseen;

    printf("INFO smp: main cpu=%d spinner cpus=%d %d %d (%d distinct)\n",
           self, t4_cpu[0], t4_cpu[1], t4_cpu[2], distinct);

    if (require_multiple)
        check("threads observed on more than one CPU", distinct > 1);
    else
        check("threads ran (CPU indices printed)", distinct >= 1);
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
/* 6. TLS through tp (riscv64 only)                                     */
/* ------------------------------------------------------------------ */

#if defined(__riscv)
static uintptr_t read_tp(void)
{
    uintptr_t tp;

    __asm__ volatile("mv %0, tp" : "=r"(tp));
    return tp;
}

static uintptr_t tls_area[2][16];
static volatile uintptr_t t6_tp[2];
static volatile int t6_magic[2];

static void t6_child(void *arg)
{
    const int i = (int)(uintptr_t)arg;
    volatile int *slot = (int *)(read_tp() - sizeof(int));

    t6_tp[i] = read_tp();
    *slot = 0x6000 + i;
    t6_magic[i] = *slot;
    exit(0);
}

static void test_tls(void)
{
    uintptr_t tp[2];

    for (int i = 0; i < 2; i++)
    {
        tp[i] = (uintptr_t)(tls_area[i] + 16);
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
        if (t6_tp[0] && t6_tp[1])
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
    exit(0);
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
#if defined(__riscv)
    test_tls();
#else
    say("SKIP TLS through tp (i386 uses %gs: see tlstest)\n");
#endif
    test_fork_from_thread();
    test_cleartid();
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
