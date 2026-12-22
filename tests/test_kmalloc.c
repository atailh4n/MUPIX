// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side tests for the real kernel heap allocator (kernel/mm/kmalloc.c).
 *
 * The real source is compiled with a faked arch memory layout (identity
 * direct map), a faked PMM contiguous allocator backed by a static
 * page-aligned working heap, and captured console/panic.
 */

#include <kernel/kmalloc.h>
#include <kernel/console.h>
#include <kernel/panic.h>
#include <kernel/pmm.h>

#include <setjmp.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Fake kernel environment                                             */
/* ------------------------------------------------------------------ */

static jmp_buf panic_jmp;
static int panic_expected;
static char panic_msg[160];

void panic(const char *msg)
{
    snprintf(panic_msg, sizeof(panic_msg), "%s", msg ? msg : "(null)");
    if (panic_expected)
        longjmp(panic_jmp, 1);
    fprintf(stderr, "unexpected kernel panic: %s\n", panic_msg);
    exit(1);
}

static unsigned console_warnings;

void console_puts(const char *s)
{
    (void)s;
    console_warnings++;
}

void console_putc(char c)
{
    (void)c;
}

void console_put_hex(uintptr_t value)
{
    (void)value;
}

/* Page-aligned working heap handed to kmalloc_init() by the fake PMM. */
#define TEST_HEAP_SIZE (64u * 1024u)
static uint8_t test_heap[TEST_HEAP_SIZE] __attribute__((aligned(4096)));
static size_t fake_pmm_requests;
static bool fake_pmm_fail;

bool pmm_alloc_contiguous(size_t num_frames, phys_addr_t *out_addr)
{
    fake_pmm_requests++;
    if (fake_pmm_fail || num_frames == 0 ||
        num_frames * PMM_FRAME_SIZE > TEST_HEAP_SIZE)
        return false;
    *out_addr = (phys_addr_t)(uintptr_t)test_heap;
    return true;
}

/* ------------------------------------------------------------------ */
/* Test harness                                                        */
/* ------------------------------------------------------------------ */

static int checks;
static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        checks++;                                                            \
        if (!(cond)) {                                                       \
            failures++;                                                      \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
        }                                                                    \
    } while (0)

static void expect_panic(const char *what, void (*fn)(void *), void *arg)
{
    panic_expected = 1;
    if (setjmp(panic_jmp) == 0)
    {
        fn(arg);
        panic_expected = 0;
        failures++;
        printf("  FAIL: expected panic for %s\n", what);
        return;
    }
    panic_expected = 0;
    checks++;
}

static void init_heap(void)
{
    panic_expected = 0;
    fake_pmm_fail = false;
    kmalloc_init(TEST_HEAP_SIZE);
}

#define ALIGN _Alignof(max_align_t)

static void test_initialization(void)
{
    printf("test: initialization and boot contract\n");

    fake_pmm_fail = true;
    fake_pmm_requests = 0;
    panic_expected = 1;
    if (setjmp(panic_jmp) == 0)
    {
        kmalloc_init(TEST_HEAP_SIZE);
        failures++;
        printf("  FAIL: kmalloc_init must panic when PMM cannot provide memory\n");
    }
    else
    {
        checks++;
        CHECK(strlen(panic_msg) != 0);
    }
    panic_expected = 0;
    fake_pmm_fail = false;

    panic_expected = 1;
    if (setjmp(panic_jmp) == 0)
    {
        kmalloc_init(8);
        failures++;
        printf("  FAIL: kmalloc_init must panic on a too-small heap\n");
    }
    else
    {
        checks++;
    }
    panic_expected = 0;

    init_heap();
    CHECK(kmalloc(16) != NULL);
}

static void test_alignment_and_overflow(void)
{
    printf("test: alignment, zero-size and overflow\n");
    init_heap();

    bool aligned = true;
    void *ptrs[64];
    for (size_t i = 0; i < 64; i++)
    {
        ptrs[i] = kmalloc(i + 1);
        if (!ptrs[i] || ((uintptr_t)ptrs[i] & (ALIGN - 1)) != 0)
            aligned = false;
    }
    CHECK(aligned);

    /* Zero-size requests still produce distinct, aligned pointers. */
    void *z1 = kmalloc(0);
    void *z2 = kmalloc(0);
    CHECK(z1 != NULL && z2 != NULL && z1 != z2);
    CHECK(((uintptr_t)z1 & (ALIGN - 1)) == 0);
    CHECK(((uintptr_t)z2 & (ALIGN - 1)) == 0);

    /* Overflowing size computations fail with NULL, not a wrapped small
     * allocation. */
    const size_t huge = (size_t)-1;
    CHECK(kmalloc(huge) == NULL);
    CHECK(kmalloc(huge - 1) == NULL);
    CHECK(kmalloc(huge - (ALIGN - 1)) == NULL);
    CHECK(kmalloc(huge / 2) == NULL);

    for (size_t i = 0; i < 64; i++)
        kfree(ptrs[i]);
    kfree(z1);
    kfree(z2);

    /* Everything coalesced back into one block: a near-heap request works. */
    void *big = kmalloc(TEST_HEAP_SIZE - 64);
    CHECK(big != NULL);
    CHECK(((uintptr_t)big & (ALIGN - 1)) == 0);
    kfree(big);

    kfree(NULL); /* documented no-op */
}

static void test_split_reuse_and_no_overlap(void)
{
    printf("test: split, reuse, no overlap and coalescing\n");
    init_heap();

    /* Fill a good part of the heap with distinct patterns. */
    void *blocks[64];
    const size_t sizes[64] = {
        1, 8, 15, 16, 17, 24, 31, 32, 33, 63, 64, 65, 100, 127, 128, 129,
        200, 255, 256, 257, 300, 400, 511, 512, 513, 700, 800, 900, 1000,
        1024, 1500, 2048, 3000, 1000, 512, 256, 128, 64, 32, 16, 8, 7, 13,
        99, 199, 299, 399, 499, 599, 699, 799, 899, 999, 1100, 1200, 1300,
        1400, 1500, 1600, 1700, 1800, 1900, 2000, 2100,
    };
    size_t total = 0;
    bool ok = true;
    for (size_t i = 0; i < 64; i++)
    {
        blocks[i] = kmalloc(sizes[i]);
        if (!blocks[i])
        {
            ok = false;
            break;
        }
        memset(blocks[i], (int)(0xA0 + i), sizes[i]);
        total += sizes[i];
        if (((uintptr_t)blocks[i] & (ALIGN - 1)) != 0)
            ok = false;
    }
    CHECK(ok);
    CHECK(total > 30000); /* the fixture really fills a large part of the heap */

    /* Patterns never overlap. */
    for (size_t i = 0; i < 64; i++)
    {
        const uint8_t *p = (const uint8_t *)blocks[i];
        for (size_t b = 0; b < sizes[i]; b++)
        {
            if (p[b] != (uint8_t)(0xA0 + i))
            {
                ok = false;
                break;
            }
        }
    }
    CHECK(ok);

    /* Free the first block and reallocate: no live block is overwritten. */
    const size_t first_size = sizes[0];
    kfree(blocks[0]);
    blocks[0] = kmalloc(first_size);
    CHECK(blocks[0] != NULL);
    memset(blocks[0], 0x5A, first_size);
    ok = true;
    for (size_t i = 1; i < 64; i++)
    {
        const uint8_t *p = (const uint8_t *)blocks[i];
        for (size_t b = 0; b < sizes[i]; b++)
        {
            if (p[b] != (uint8_t)(0xA0 + i))
            {
                ok = false;
                break;
            }
        }
    }
    CHECK(ok);

    for (size_t i = 0; i < 64; i++)
        kfree(blocks[i]);

    /* After freeing everything, the whole heap is one block again. */
    void *whole1 = kmalloc(TEST_HEAP_SIZE / 2);
    void *whole2 = kmalloc(TEST_HEAP_SIZE / 2 - 256);
    CHECK(whole1 != NULL && whole2 != NULL);
    kfree(whole1);
    kfree(whole2);
}

static void fatal_oom_call(void *arg)
{
    (void)arg;
    (void)kmalloc_fatal(512, "test fatal OOM");
}

static void test_oom_and_fatal(void)
{
    printf("test: OOM returns NULL; kmalloc_fatal panics\n");
    init_heap();
    CHECK(fake_pmm_requests > 0);

    void *chunks[512];
    size_t n = 0;
    while (n < 512)
    {
        chunks[n] = kmalloc(512);
        if (!chunks[n])
            break;
        n++;
    }
    CHECK(n > 0 && n < 512);

    /* Drain the tail so even the minimum-size request fails. */
    static void *smalls[4096];
    size_t ns = 0;
    while (ns < 4096)
    {
        smalls[ns] = kmalloc(ALIGN);
        if (!smalls[ns])
            break;
        ns++;
    }
    CHECK(ns > 0 && ns < 4096);

    /* Exhausted: kmalloc returns NULL and changes nothing. */
    CHECK(kmalloc(512) == NULL);
    CHECK(kmalloc(1) == NULL);
    CHECK(kmalloc(0) == NULL);

    /* The explicit fatal policy panics when that same request fails. */
    expect_panic("kmalloc_fatal OOM", fatal_oom_call, NULL);

    for (size_t i = 0; i < n; i++)
        kfree(chunks[i]);
    for (size_t i = 0; i < ns; i++)
        kfree(smalls[i]);
    CHECK(kmalloc(512) != NULL);

    init_heap();
    void *big = kmalloc_fatal(TEST_HEAP_SIZE / 2, "test");
    CHECK(big != NULL);
    kfree(big);
}

static void free_bad_unaligned(void *p) { kfree((uint8_t *)p + 1); }
static void free_bad_inside(void *p) { kfree((uint8_t *)p + ALIGN); }
static void free_bad_before_heap(void *p) { kfree((uint8_t *)p - 64); }
static void free_double(void *p)
{
    kfree(p);
    kfree(p);
}

static void test_bad_frees(void)
{
    printf("test: invalid-free and double-free detection\n");

    init_heap();
    void *p = kmalloc(64);
    CHECK(p != NULL);

    const unsigned warnings_before = console_warnings;
    expect_panic("misaligned free", free_bad_unaligned, p);
    expect_panic("interior pointer free", free_bad_inside, p);
    expect_panic("pointer before heap", free_bad_before_heap, p);
    /* A bad free is a probe event now: the kernel does not format a
     * warning line unless CONFIG_DEBUG is on.  The panic still fires. */
    CHECK(console_warnings == warnings_before);

    expect_panic("double free (still allocated)", free_double, p);

    /* Double free after coalescing: the absorbed header must not look
     * live to kfree(). */
    init_heap();
    void *a = kmalloc(64);
    void *b = kmalloc(64);
    CHECK(a != NULL && b != NULL);
    kfree(a);
    kfree(b); /* merges b into a; b's header is absorbed */
    expect_panic("double free after coalesce", free_double, b);

    /* Invalid free of an unaligned stack address. */
    int local = 0;
    expect_panic("stack address", free_bad_unaligned, &local);

    /* Heap still works after rejected frees? Each panic test re-inited. */
    init_heap();
    void *q = kmalloc(128);
    CHECK(q != NULL);
    memset(q, 0x77, 128);
    kfree(q);
}

static void fatal_too_big(void *arg)
{
    (void)arg;
    (void)kmalloc_fatal(TEST_HEAP_SIZE + 4096, "too big");
}

int main(void)
{
    test_initialization();
    test_alignment_and_overflow();
    test_split_reuse_and_no_overlap();
    test_oom_and_fatal();
    test_bad_frees();

    init_heap();
    expect_panic("kmalloc_fatal too large", fatal_too_big, NULL);

    printf("\n%d checks, %d failures\n", checks, failures);
    if (failures != 0)
    {
        printf("kmalloc tests FAILED\n");
        return 1;
    }
    printf("kmalloc tests PASSED\n");
    return 0;
}
