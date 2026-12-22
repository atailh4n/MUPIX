// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * Host-side unit & stress test for the real user-space heap allocator
 * (libc/src/heap.c), compiled with brk/sleep/malloc/free/calloc/realloc
 * renamed so it runs directly on top of a simulated brk() arena.
 */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern void *mupix_malloc(size_t size);
extern void mupix_free(void *ptr);
extern void *mupix_calloc(size_t n, size_t size);
extern void *mupix_realloc(void *ptr, size_t size);

#define ARENA_SIZE (8u * 1024u * 1024u)
static uint8_t arena[ARENA_SIZE] __attribute__((aligned(4096)));
static size_t arena_brk;

void *test_brk(void *addr)
{
    if (!addr)
        return arena + arena_brk;

    const uintptr_t base = (uintptr_t)arena;
    const uintptr_t req = (uintptr_t)addr;
    if (req < base || req > base + ARENA_SIZE)
        return arena + arena_brk;
    arena_brk = (size_t)(req - base);
    return arena + arena_brk;
}

unsigned int test_sleep(unsigned int s)
{
    (void)s;
    return 0;
}

static int checks;
static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        checks++;                                                            \
        if (!(cond)) {                                                       \
            failures++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
        }                                                                    \
    } while (0)

int main(void)
{
    /* 1. Basic allocation, 16-byte alignment, zero-size, overflow. */
    CHECK(mupix_malloc(0) == NULL);
    CHECK(mupix_malloc((size_t)-1) == NULL);
    CHECK(mupix_calloc((size_t)-1, 4) == NULL);

    void *a = mupix_malloc(1);
    void *b = mupix_malloc(37);
    void *c = mupix_malloc(512);
    CHECK(a != NULL && b != NULL && c != NULL);
    CHECK(((uintptr_t)a & 15u) == 0);
    CHECK(((uintptr_t)b & 15u) == 0);
    CHECK(((uintptr_t)c & 15u) == 0);

    memset(a, 0xAA, 1);
    memset(b, 0xBB, 37);
    memset(c, 0xCC, 512);

    /* 2. Forward & backward coalescing reuses space without growing brk. */
    const size_t brk_before = arena_brk;
    mupix_free(b);
    mupix_free(a);
    mupix_free(c);

    void *merged = mupix_malloc(512);
    CHECK(merged != NULL);
    CHECK(arena_brk == brk_before);

    /* 3. calloc zeroes recycled memory. */
    uint8_t *z = mupix_calloc(64, 4);
    CHECK(z != NULL);
    int all_zero = 1;
    for (int i = 0; i < 256; i++)
        if (z[i] != 0)
            all_zero = 0;
    CHECK(all_zero);

    /* 4. realloc: in-place growth into freed neighbour and shrink+split. */
    void *r1 = mupix_malloc(64);
    void *r2 = mupix_malloc(256);
    CHECK(r1 != NULL && r2 != NULL);
    memset(r1, 0x5A, 64);
    mupix_free(r2);
    void *r1_grown = mupix_realloc(r1, 200);
    CHECK(r1_grown == r1); /* expanded in-place */
    int preserved = 1;
    for (int i = 0; i < 64; i++)
        if (((uint8_t *)r1_grown)[i] != 0x5A)
            preserved = 0;
    CHECK(preserved);

    void *r1_shrunk = mupix_realloc(r1_grown, 32);
    CHECK(r1_shrunk == r1_grown);

    /* 5. Invalid / misaligned / out-of-bounds / double-free immunity. */
    int stack_var = 42;
    mupix_free(NULL);
    mupix_free(&stack_var);
    mupix_free((uint8_t *)r1_shrunk + 3);
    mupix_free(r1_shrunk);
    mupix_free(r1_shrunk); /* double free must be ignored safely */
    CHECK(mupix_realloc(&stack_var, 64) == NULL);

    mupix_free(merged);
    mupix_free(z);

    /* 6. O(1) segregated-bin stress: 10,000 mixed allocations and frees. */
    static void *ptrs[2048];
    uint32_t rng = 0x12345678u;
    for (int i = 0; i < 2048; i++)
        ptrs[i] = NULL;

    for (int iter = 0; iter < 10000; iter++)
    {
        rng = rng * 1664525u + 1013904223u;
        const int slot = (int)(rng & 2047u);
        if (ptrs[slot])
        {
            mupix_free(ptrs[slot]);
            ptrs[slot] = NULL;
        }
        else
        {
            const size_t sz = (size_t)((rng >> 16) % 1024u) + 1u;
            ptrs[slot] = mupix_malloc(sz);
            CHECK(ptrs[slot] != NULL);
            if (ptrs[slot])
            {
                CHECK(((uintptr_t)ptrs[slot] & 15u) == 0);
                ((uint8_t *)ptrs[slot])[0] = (uint8_t)slot;
                ((uint8_t *)ptrs[slot])[sz - 1] = (uint8_t)(slot ^ 0x55u);
            }
        }
    }
    for (int i = 0; i < 2048; i++)
    {
        if (ptrs[i])
        {
            mupix_free(ptrs[i]);
            ptrs[i] = NULL;
        }
    }

    /* After freeing everything, a large allocation fits without growing brk. */
    const size_t peak_brk = arena_brk;
    void *big = mupix_malloc(32768);
    CHECK(big != NULL && arena_brk == peak_brk);
    mupix_free(big);

    printf("libc heap: %d checks, %d failures (arena used %zu KiB)\n",
           checks, failures, arena_brk / 1024);
    return failures == 0 ? 0 : 1;
}
