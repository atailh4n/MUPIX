// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/tlstest - %gs thread-local storage through the per-process LDT
 *
 * Exercises the i386 TLS ABI (sdk/ABI.md):
 *
 *   - set_thread_area(-1) allocates the first free LDT entry and the
 *     kernel writes the number back; %gs becomes (entry<<3)|7,
 *   - get_thread_area round-trips the descriptor,
 *   - a variable read/written through %gs really lives in the block the
 *     descriptor's base points at,
 *   - fork copies the LDT with the address space: the child sees the same
 *     base and its writes stay private,
 *   - two processes with different TLS bases do not disturb each other,
 *   - two threads of ONE process (clone + CLONE_SETTLS with a user_desc)
 *     get separate LDT entries and separate TLS blocks -- the case a
 *     per-process LDT has to get right.
 *
 * Prints one PASS/FAIL line per check. Only i386 uses the LDT.
 */
#include <stdint.h>
#include <unistd.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

#if defined(__i386__)

/* Four 4 KiB TLS blocks: a descriptor base is a plain linear address.
 * [0] is this process's main-thread block, [1] the fork children's,
 * [2]/[3] belong to the two test threads. */
static uint8_t tls_area[4][4096] __attribute__((aligned(16)));

/* The first word of the block the current %gs base points at. */
static uint32_t gs_peek(void)
{
    uint32_t v;
    __asm__ volatile("movl %%gs:0, %0" : "=r"(v));
    return v;
}

static void gs_poke(uint32_t v)
{
    __asm__ volatile("movl %0, %%gs:0" : : "r"(v) : "memory");
}

static uint16_t gs_selector(void)
{
    uint16_t s;
    __asm__ volatile("movw %%gs, %0" : "=r"(s));
    return s;
}

static int install_tls(void *base)
{
    struct user_desc ud;

    memset(&ud, 0, sizeof(ud));
    ud.entry_number = (unsigned int)-1;
    ud.base_addr = (unsigned int)(uintptr_t)base;
    ud.limit = 0xfffff;
    ud.seg_32bit = 1;
    ud.limit_in_pages = 1;
    ud.useable = 1;
    return set_thread_area(&ud) == 0 ? (int)ud.entry_number : -1;
}

static void yield_cpu(void)
{
    syscall(3, 0, 0, 0);
}

/* ------------------------------------------------------------------ */
/* set_thread_area / get_thread_area / %gs addressing                   */
/* ------------------------------------------------------------------ */

static void test_set_thread_area(void)
{
    struct user_desc ud;
    const int entry = install_tls(tls_area[0]);

    check("set_thread_area(-1) returns 0 and a TLS entry",
          entry >= 3);
    check("the first TLS entry is LDT entry 3", entry == 3);
    check("%gs is the LDT selector of that entry (entry*8+7)",
          gs_selector() == (uint16_t)((entry << 3) | 7));

    memset(&ud, 0, sizeof(ud));
    ud.entry_number = (unsigned int)entry;
    check("get_thread_area succeeds", get_thread_area(&ud) == 0);
    check("get_thread_area returns the installed base",
          ud.base_addr == (unsigned int)(uintptr_t)tls_area[0]);
    check("get_thread_area returns a 32-bit page-granular usable data segment",
          ud.seg_32bit == 1 && ud.limit_in_pages == 1 && ud.useable == 1 &&
          ud.contents == 0 && ud.seg_not_present == 0);

    ((uint32_t *)tls_area[0])[0] = 0x5EED1234;
    check("%gs:0 reads the block the base points at",
          gs_peek() == 0x5EED1234);
    gs_poke(0xCAFEF00D);
    check("writing through %gs updates that block",
          ((uint32_t *)tls_area[0])[0] == 0xCAFEF00D);
}

/* ------------------------------------------------------------------ */
/* fork: the LDT is copied with the address space                       */
/* ------------------------------------------------------------------ */

static void test_fork_inherits(void)
{
    int status = -1;

    gs_poke(0x11111111);

    const int pid = fork();

    if (pid == 0)
    {
        /* Same base address, private copy of the address space. */
        const int ok = gs_peek() == 0x11111111;
        gs_poke(0x22222222);
        exit(ok && gs_peek() == 0x22222222 ? 0 : 1);
    }

    if (pid < 0)
    {
        check("fork (tls)", 0);
        return;
    }
    check("fork (tls)", wait(&status) == pid);
    check("the forked child inherits the TLS descriptor", status == 0);
    check("the child's TLS write stays private", gs_peek() == 0x11111111);
}

/* ------------------------------------------------------------------ */
/* two processes with different TLS bases                               */
/* ------------------------------------------------------------------ */

static void test_two_processes(void)
{
    int pids[2];
    int ok = 1;

    gs_poke(0xAAAAAAAA);

    for (int i = 0; i < 2; i++)
    {
        pids[i] = fork();
        if (pids[i] == 0)
        {
            /*
             * Re-point this process's own entry at its own block.  The
             * entry number is reused (entry_number = -1 keeps it), only
             * the base changes.
             */
            const int entry = install_tls(tls_area[i]);

            if (entry < 0 || gs_selector() != (uint16_t)((entry << 3) | 7))
                exit(1);

            for (uint32_t round = 0; round < 200; round++)
            {
                gs_poke(0x10000000u * (uint32_t)(i + 1) + round);
                yield_cpu();
                if (gs_peek() != 0x10000000u * (uint32_t)(i + 1) + round)
                    exit(2);
            }
            exit(0);
        }
        if (pids[i] < 0)
            ok = 0;
    }

    /* Let both children run while this process keeps its own TLS. */
    for (uint32_t round = 0; round < 200; round++)
    {
        if (gs_peek() != 0xAAAAAAAA)
            ok = 0;
        yield_cpu();
    }

    for (int i = 0; i < 2; i++)
    {
        int st = -1;
        const int reaped = wait(&st);

        if (reaped <= 0)
            ok = 0;
        else if (st != 0)
        {
            printf("tlstest: child %d exited with %d\n", reaped, st);
            ok = 0;
        }
    }
    check("two processes with different TLS bases stay isolated", ok);
    check("this process's TLS base was not touched by them",
          gs_peek() == 0xAAAAAAAA);
}

/* ------------------------------------------------------------------ */
/* two threads of one process: separate LDT entries                     */
/* ------------------------------------------------------------------ */

#define MAX_SPAWNS 8
#define THREAD_STACK_SIZE 16384

static uint8_t thread_stacks[MAX_SPAWNS][THREAD_STACK_SIZE]
    __attribute__((aligned(16)));
static int next_stack;

static volatile uint16_t t_thread_gs[2];
static volatile uint32_t t_thread_seen[2];
static volatile int t_thread_done[2];
static unsigned int t_thread_entry[2];

static void t_thread(void *arg)
{
    const int i = (int)(uintptr_t)arg;

    t_thread_gs[i] = gs_selector();
    t_thread_seen[i] = gs_peek();
    /* Prove the block is private: write, yield, read back. */
    gs_poke(0x7000 + (uint32_t)i);
    for (int n = 0; n < 20; n++)
        yield_cpu();
    if (gs_peek() != 0x7000 + (uint32_t)i)
        t_thread_seen[i] = 0xDEAD;

    t_thread_done[i] = 1;
    exit(0);
}

static int spawn_thread(int i, uintptr_t tls)
{
    struct user_desc *ud = (struct user_desc *)tls;
    const uintptr_t stack =
        (uintptr_t)(thread_stacks[next_stack++] + THREAD_STACK_SIZE);

    memset(ud, 0, sizeof(*ud));
    ud->entry_number = (unsigned int)-1;
    ud->base_addr = (unsigned int)(uintptr_t)tls_area[i + 2];
    ud->limit = 0xfffff;
    ud->seg_32bit = 1;
    ud->limit_in_pages = 1;
    ud->useable = 1;

    return mupix_thread_start(t_thread, (void *)(uintptr_t)i, stack, tls, NULL, NULL, 0);
}

static void test_threads(void)
{
    struct user_desc ud[2];

    gs_poke(0xAAAAAAAA);
    ((uint32_t *)tls_area[2])[0] = 0xA0;
    ((uint32_t *)tls_area[3])[0] = 0xB0;

    const int t0 = spawn_thread(0, (uintptr_t)&ud[0]);
    const int t1 = spawn_thread(1, (uintptr_t)&ud[1]);

    check("clone(CLONE_SETTLS) creates threads", t0 > 0 && t1 > 0);

    for (int budget = 0; budget < 200000; budget++)
    {
        if (t_thread_done[0] && t_thread_done[1])
            break;
        yield_cpu();
    }

    check("each thread sees its own TLS block",
          t_thread_seen[0] == 0xA0 && t_thread_seen[1] == 0xB0);
    check("each thread got a distinct LDT entry",
          t_thread_gs[0] != t_thread_gs[1] && t_thread_gs[0] != 0x23 &&
          t_thread_gs[1] != 0x23);
    check("the parent's TLS is unchanged",
          gs_peek() == 0xAAAAAAAA);
}

#else /* !__i386__ */

static void test_set_thread_area(void)
{
    printf("SKIP i386 LDT tests. Run thtest for native TLS.\n");
}

static void test_fork_inherits(void) {}
static void test_two_processes(void) {}
static void test_threads(void) {}

#endif

int main(void)
{
    test_set_thread_area();
    test_fork_inherits();
    test_two_processes();
    test_threads();

    printf("tlstest: %d passed, %d failed\n", passes, failures);
    if (failures)
    {
        write(1, "TLSTEST RESULT: FAIL\n", 21);
        return 1;
    }
    write(1, "TLSTEST RESULT: PASS\n", 21);
    return 0;
}
