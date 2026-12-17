// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/futextest - futex(2), CLEARTID and user-space lock tests
 *
 * Exercises the kernel futex (syscall 63) and the CLONE_CHILD_CLEARTID /
 * set_tid_address exit-wake protocol (syscalls 59/64) through the public
 * ABI:
 *
 *   - WAIT with a mismatched value returns -EAGAIN without blocking,
 *   - WAIT blocks and is woken by another thread's WAKE(1),
 *   - WAKE(n) wakes exactly n of m waiters,
 *   - WAIT_BITSET/WAKE_BITSET match on the bitset,
 *   - a 5-tick relative timeout returns -ETIMEDOUT and the task keeps
 *     running,
 *   - a futex word in a shm mapping is shared across processes even when
 *     they map it at different virtual addresses,
 *   - a joiner blocked on the CLONE_CHILD_CLEARTID word is woken when the
 *     thread exits (the word is 0),
 *   - two threads contend on a hand-written mutex built from atomics +
 *     futex (10000 increments, correct sum).
 *
 * Prints one PASS/FAIL line per check and a summary.  Run it from the
 * shell: `futextest`.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sched.h>

/* Raw six-argument syscall entry from the in-tree libc (errno.c). */
extern uintptr_t syscall6(uintptr_t num, uintptr_t a, uintptr_t b,
                          uintptr_t c, uintptr_t d, uintptr_t e,
                          uintptr_t f);

/* Kernel futex ABI (kernel/include/kernel/futex.h). */
#define FUTEX_WAIT        0
#define FUTEX_WAKE        1
#define FUTEX_WAIT_BITSET 9
#define FUTEX_WAKE_BITSET 10
#define FUTEX_PRIVATE_FLAG 128

#define SYS_FUTEX 63
#define SYS_SLEEP 8
#define SYS_YIELD 3

#define MAX_SPAWNS 16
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

static void thread_yield(void)
{
    syscall(SYS_YIELD, 0, 0, 0);
}

static void sleep_ticks(int ticks)
{
    syscall(SYS_SLEEP, (uintptr_t)ticks, 0, 0);
}

/*
 * futex(uaddr, op, val, timeout, uaddr2, val3)
 *
 * Returns the kernel result through the libc errno translation: 0 or a
 * non-negative count on success, -1 with errno set on failure.
 */
static int futex(int *uaddr, int op, int val, void *timeout, int *uaddr2,
                 int val3)
{
    return (int)syscall6(SYS_FUTEX, (uintptr_t)uaddr, (uintptr_t)op,
                         (uintptr_t)val, (uintptr_t)timeout,
                         (uintptr_t)uaddr2, (uintptr_t)val3);
}

/* The timeout argument: two 64-bit fields, seconds then nanoseconds,
 * whatever the architecture's word size (Linux LP64 layout). */
struct futex_ts
{
    int64_t sec;
    int64_t nsec;
};

/* ------------------------------------------------------------------ */
/* Thread launcher (same pattern as user/thtest)                        */
/* ------------------------------------------------------------------ */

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
        /*
         * Keep the parent's esp in a callee-saved register, not on the
         * child stack: the child's first function prologue would overwrite
         * it while the parent is still returning from the syscall.
         */
        "movl %esp, %ebp\n"
        "movl 0(%eax), %ebx\n"   /* flags */
        "movl 8(%eax), %edx\n"   /* ptid */
        "movl 12(%eax), %esi\n"  /* ctid */
        "movl 16(%eax), %edi\n"  /* tls */
        "movl $59, %eax\n"
        "int $0x80\n"
        "testl %eax, %eax\n"
        "jz 1f\n"
        "movl %ebp, %esp\n"      /* parent */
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
#error "futextest: unsupported architecture"
#endif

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
 * Spawn a thread.  @ptid/@ctid are the matching user words (either may be
 * NULL); @extra adds flags such as CLONE_CHILD_CLEARTID.  Returns the
 * child tid or -1.
 */
static int spawn_thread(void (*fn)(void *), void *arg, int *ptid, int *ctid,
                        uintptr_t extra)
{
    spawn_t s;

    /*
     * A CLEARTID word is also the join word: let the kernel publish the tid
     * into it before the child can run, so thread_join() never mistakes
     * "not started yet" for "already exited".
     */
    if (ctid)
    {
        extra |= CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID;
        if (!ptid)
            ptid = ctid;
    }

    s.flags = CLONE_THREAD_FLAGS | extra;
    s.stack = alloc_stack();
    if (!s.stack)
        return -1;
    s.ptid = (uintptr_t)ptid;
    s.ctid = (uintptr_t)ctid;
    s.tls = 0;
    s.fn = (uintptr_t)fn;
    s.arg = (uintptr_t)arg;

    return thread_spawn(&s);
}

/*
 * Join a thread through its CLEARTID word: the word holds the tid while
 * the thread lives and is zeroed (with a futex wake) at exit.
 */
static void thread_join(volatile int *tidword)
{
    for (;;)
    {
        const int v = *tidword;

        if (v == 0)
            return;
        futex((int *)tidword, FUTEX_WAIT, v, 0, 0, 0);
    }
}

/* ------------------------------------------------------------------ */
/* 1. WAIT with a mismatched value                                      */
/* ------------------------------------------------------------------ */

static void test_wait_mismatch(void)
{
    int word = 0;

    errno = 0;
    const int r = futex(&word, FUTEX_WAIT, 1234, 0, 0, 0);
    check("WAIT mismatched value -> -EAGAIN immediately",
          r == -1 && errno == EAGAIN);
}

/* ------------------------------------------------------------------ */
/* 2. WAKE with no waiter                                              */
/* ------------------------------------------------------------------ */

static void test_wake_no_waiter(void)
{
    int word = 0;

    const int r = futex(&word, FUTEX_WAKE, 1, 0, 0, 0);
    check("WAKE with no waiter returns 0", r == 0);
}

/* ------------------------------------------------------------------ */
/* 3. WAIT blocks, another thread changes the word and wakes            */
/* ------------------------------------------------------------------ */

static int ww_word;
static int ww_go;
static volatile int ww_result = 99;
static volatile int ww_seen;

static void ww_waiter(void *arg)
{
    (void)arg;

    ww_go = 1;
    ww_result = futex(&ww_word, FUTEX_WAIT, 0, 0, 0, 0);
    ww_seen = ww_word;
    exit(0);
}

static void test_wait_wake(void)
{
    int tidword = 0;

    ww_word = 0;
    ww_go = 0;
    ww_result = 99;
    ww_seen = 0;

    if (spawn_thread(ww_waiter, 0, 0, &tidword,
                     CLONE_CHILD_CLEARTID) <= 0)
    {
        check("spawn waiter", 0);
        return;
    }

    while (!ww_go)
        thread_yield();
    sleep_ticks(5); /* let the waiter actually block */

    ww_word = 7;
    const int woken = futex(&ww_word, FUTEX_WAKE, 1, 0, 0, 0);
    check("WAKE(1) wakes one waiter", woken == 1);

    thread_join((volatile int *)&tidword);
    check("WAIT returns 0 when woken", ww_result == 0);
    check("waiter observes the new value", ww_seen == 7);
}

/* ------------------------------------------------------------------ */
/* 4. WAKE(n) wakes exactly n of m                                     */
/* ------------------------------------------------------------------ */

#define NWAKERS 4

static int wn_word;
static volatile int wn_count;
static volatile int wn_entered;

static void wn_waiter(void *arg)
{
    (void)arg;

    __atomic_add_fetch(&wn_entered, 1, __ATOMIC_SEQ_CST);
    futex(&wn_word, FUTEX_WAIT, 0, 0, 0, 0);
    __atomic_add_fetch(&wn_count, 1, __ATOMIC_SEQ_CST);
    exit(0);
}

static void test_wake_n(void)
{
    int tidwords[NWAKERS];

    wn_word = 0;
    wn_count = 0;
    wn_entered = 0;

    for (int i = 0; i < NWAKERS; i++)
    {
        tidwords[i] = 0;
        if (spawn_thread(wn_waiter, 0, 0, &tidwords[i],
                         CLONE_CHILD_CLEARTID) <= 0)
        {
            check("spawn 4 waiters", 0);
            return;
        }
    }

    while (wn_entered < NWAKERS)
        thread_yield();
    sleep_ticks(20);

    const int first = futex(&wn_word, FUTEX_WAKE, 2, 0, 0, 0);
    check("WAKE(2) reports 2", first == 2);

    for (int i = 0; i < 40 && wn_count < 2; i++)
        sleep_ticks(1);
    check("WAKE(2) wakes exactly 2 of 4", wn_count == 2);

    sleep_ticks(10);
    check("no extra waiter woke", wn_count == 2);

    const int rest = futex(&wn_word, FUTEX_WAKE, 10, 0, 0, 0);
    check("WAKE(10) wakes the remaining 2", rest == 2);

    for (int i = 0; i < NWAKERS; i++)
        thread_join((volatile int *)&tidwords[i]);
}

/* ------------------------------------------------------------------ */
/* 5. Bitsets                                                          */
/* ------------------------------------------------------------------ */

static int bs_word;
static volatile int bs_entered;
static volatile int bs_woke;

static void bs_waiter(void *arg)
{
    (void)arg;

    bs_entered = 1;
    futex(&bs_word, FUTEX_WAIT_BITSET, 0, 0, 0, 2);
    bs_woke = 1;
    exit(0);
}

static void test_bitset(void)
{
    int tidword = 0;

    bs_word = 0;
    bs_entered = 0;
    bs_woke = 0;

    if (spawn_thread(bs_waiter, 0, 0, &tidword, CLONE_CHILD_CLEARTID) <= 0)
    {
        check("spawn bitset waiter", 0);
        return;
    }

    while (!bs_entered)
        thread_yield();
    sleep_ticks(5);

    const int wrong = futex(&bs_word, FUTEX_WAKE_BITSET, 1, 0, 0, 1);
    check("WAKE_BITSET(1) does not match bitset 2", wrong == 0);

    sleep_ticks(2);
    check("bitset-2 waiter stays blocked", bs_woke == 0);

    const int right = futex(&bs_word, FUTEX_WAKE_BITSET, 1, 0, 0, 2);
    check("WAKE_BITSET(2) wakes it", right == 1);

    thread_join((volatile int *)&tidword);
    check("bitset waiter woke", bs_woke == 1);

    errno = 0;
    const int zero = futex(&bs_word, FUTEX_WAKE_BITSET, 1, 0, 0, 0);
    check("zero bitset -> -EINVAL", zero == -1 && errno == EINVAL);
}

/* ------------------------------------------------------------------ */
/* 6. Timeout                                                          */
/* ------------------------------------------------------------------ */

static void test_timeout(void)
{
    struct futex_ts ts = { 0, 50000000 }; /* 50 ms = 5 ticks at 100 Hz */
    int word = 0;

    errno = 0;
    const int r = futex(&word, FUTEX_WAIT, 0, &ts, 0, 0);
    check("WAIT with a 5-tick timeout -> -ETIMEDOUT",
          r == -1 && errno == ETIMEDOUT);

    /* The thread must still be runnable: a yield returns. */
    thread_yield();
    check("task keeps running after the timeout", 1);

    /* An absolute deadline in the past times out without blocking. */
    struct futex_ts past = { 0, 0 };
    errno = 0;
    const int r2 = futex(&word, FUTEX_WAIT_BITSET, 0, &past, 0,
                         0xffffffff);
    check("WAIT_BITSET with a past absolute deadline -> -ETIMEDOUT",
          r2 == -1 && errno == ETIMEDOUT);
}

/* ------------------------------------------------------------------ */
/* 7. Bad address                                                      */
/* ------------------------------------------------------------------ */

static void test_bad_address(void)
{
    errno = 0;
    const int r = futex((int *)(uintptr_t)0x60000000, FUTEX_WAIT, 0, 0, 0, 0);
    check("unmapped futex word -> -EFAULT", r == -1 && errno == EFAULT);
}

/* ------------------------------------------------------------------ */
/* 8. Cross-process futex through shm                                  */
/* ------------------------------------------------------------------ */

#define XP_PARENT_ADDR 0x40000000
#define XP_CHILD_ADDR  0x42000000

static void test_cross_process(void)
{
    const int fd = shm_create(4096);

    if (fd < 0)
    {
        check("shm_create", 0);
        return;
    }

    const int pid = fork();
    if (pid == 0)
    {
        /* Child: map the object at a DIFFERENT address, wait for the
         * parent to be ready, then write and wake. */
        if (shm_map(fd, (void *)(uintptr_t)XP_CHILD_ADDR, 1) < 0)
            exit(2);

        volatile int *w = (volatile int *)(uintptr_t)XP_CHILD_ADDR;

        while (w[1] == 0)
            futex((int *)&w[1], FUTEX_WAIT, 0, 0, 0, 0);

        /* Give the parent time to block on the word at the other VA. */
        sleep_ticks(5);

        w[0] = 42;
        futex((int *)&w[0], FUTEX_WAKE, 1, 0, 0, 0);
        exit(0);
    }

    if (pid < 0)
    {
        check("fork for the shm futex", 0);
        return;
    }

    if (shm_map(fd, (void *)(uintptr_t)XP_PARENT_ADDR, 1) < 0)
    {
        check("parent shm_map", 0);
        wait(0);
        return;
    }

    volatile int *w = (volatile int *)(uintptr_t)XP_PARENT_ADDR;

    w[1] = 1; /* "parent mapped" */
    futex((int *)&w[1], FUTEX_WAKE, 1, 0, 0, 0);

    errno = 0;
    const int r = futex((int *)&w[0], FUTEX_WAIT, 0, 0, 0, 0);
    check("cross-process WAIT is woken", r == 0);
    check("cross-process waiter sees the shared write", w[0] == 42);

    int status = 0;
    wait(&status);
    check("shm peer exited cleanly", status == 0);

    shm_unmap((void *)(uintptr_t)XP_PARENT_ADDR);
}

/* ------------------------------------------------------------------ */
/* 9. CLONE_CHILD_CLEARTID wakes the joiner                            */
/* ------------------------------------------------------------------ */

static volatile int ct_word;
static volatile int ct_go;
static volatile int ct_ran;

static void ct_child(void *arg)
{
    (void)arg;

    while (!ct_go)
        thread_yield();

    /* Stay alive long enough for the joiner to block on the tid word. */
    sleep_ticks(2);
    ct_ran = 1;
    exit(0);
}

static void test_cleartid(void)
{
    ct_word = 0;
    ct_go = 0;
    ct_ran = 0;

    const int tid = spawn_thread(ct_child, 0, (int *)&ct_word,
                                 (int *)&ct_word,
                                 CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID);
    if (tid <= 0)
    {
        check("spawn CLEARTID thread", 0);
        return;
    }

    check("PARENT_SETTID wrote the tid", ct_word == tid);

    ct_go = 1;

    errno = 0;
    const int r = futex((int *)&ct_word, FUTEX_WAIT, tid, 0, 0, 0);
    check("joiner blocked on ctid is woken", r == 0);
    check("ctid word is 0 after thread exit", ct_word == 0);
    check("CLEARTID thread ran", ct_ran == 1);
}

/* ------------------------------------------------------------------ */
/* 10. Hand-written mutex: 2 threads, 10000 increments                  */
/* ------------------------------------------------------------------ */

#define MUTEX_INCREMENTS 5000

static int mu_lock;
static int mu_counter;

static void mu_thread(void *arg)
{
    (void)arg;

    for (int i = 0; i < MUTEX_INCREMENTS; i++)
    {
        while (__atomic_exchange_n(&mu_lock, 1, __ATOMIC_ACQUIRE))
            futex(&mu_lock, FUTEX_WAIT, 1, 0, 0, 0);

        mu_counter++;

        __atomic_store_n(&mu_lock, 0, __ATOMIC_RELEASE);
        futex(&mu_lock, FUTEX_WAKE, 1, 0, 0, 0);
    }
    exit(0);
}

static void test_mutex(void)
{
    int tidwords[2] = { 0, 0 };

    mu_lock = 0;
    mu_counter = 0;

    for (int i = 0; i < 2; i++)
    {
        if (spawn_thread(mu_thread, 0, 0, &tidwords[i],
                         CLONE_CHILD_CLEARTID) <= 0)
        {
            check("spawn mutex threads", 0);
            return;
        }
    }

    for (int i = 0; i < 2; i++)
        thread_join((volatile int *)&tidwords[i]);

    check("mutex-protected sum is 10000", mu_counter == 10000);
    check("mutex is unlocked at the end", mu_lock == 0);
}

/* ------------------------------------------------------------------ */

int main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    printf("futextest: futex, CLEARTID and user-space locks\n");

    test_wait_mismatch();
    test_wake_no_waiter();
    test_wait_wake();
    test_wake_n();
    test_bitset();
    test_timeout();
    test_bad_address();
    test_cross_process();
    test_cleartid();
    test_mutex();

    printf("futextest: %d passed, %d failed\n", passes, failures);
    return failures ? 1 : 0;
}
