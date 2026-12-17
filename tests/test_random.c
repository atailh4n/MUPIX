// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side tests for the kernel CSPRNG (kernel/random/random.c).
 *
 * The real kernel source is compiled on the host (see
 * scripts/run_tests.sh) with the arch entropy hook and the few kernel
 * symbols used by random_init() stubbed below.  The spinlock header comes
 * from arch/i386/include, whose irqsave path is a documented no-op in
 * host builds.
 *
 * What is NOT testable here: the real spinlock/irqsave path and the
 * quality of the boot entropy (rdtsc/rdtime jitter).  Those only run on
 * the target under QEMU.
 */

#include <kernel/pmm.h>
#include <kernel/random.h>
#include <kernel/sched.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Test harness                                                        */
/* ------------------------------------------------------------------ */

static int tests_passed = 0;
static int tests_failed = 0;

#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        if (cond) {                                                            \
            printf("  PASS: %s\n", msg);                                        \
            tests_passed++;                                                    \
        } else {                                                               \
            printf("  FAIL: %s\n", msg);                                        \
            tests_failed++;                                                    \
        }                                                                      \
    } while (0)

/* ------------------------------------------------------------------ */
/* Kernel symbols required by random.c                                 */
/* ------------------------------------------------------------------ */

/* Linker symbols used by arch_kernel_phys_start()/end() on i386. */
uint8_t __kernel_start;
uint8_t __kernel_end;

/* Arch entropy hook: deterministic on the host, just to have a value. */
uint64_t arch_entropy_sample(void)
{
    static uint64_t n;
    n = n * 6364136223846793005ULL + 1442695040888963407ULL;
    return n;
}

uint64_t sched_get_ticks(void)
{
    return 0;
}

pmm_stats_t pmm_get_stats(void)
{
    pmm_stats_t stats = {0};
    return stats;
}

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* ------------------------------------------------------------------ */
/* RFC 8439 section 2.3.2 ChaCha20 block test vector                    */
/* ------------------------------------------------------------------ */

static void test_chacha20_vector(void)
{
    uint8_t key[32];
    const uint8_t nonce[12] = {0, 0, 0, 9, 0, 0, 0, 0x4a, 0, 0, 0, 0};
    uint32_t state[16];
    uint32_t out[16];

    static const uint8_t expected[64] = {
        0x10, 0xf1, 0xe7, 0xe4, 0xd1, 0x3b, 0x59, 0x15, 0x50, 0x0f, 0xdd, 0x1f,
        0xa3, 0x20, 0x71, 0xc4, 0xc7, 0xd1, 0xf4, 0xc7, 0x33, 0xc0, 0x68, 0x03,
        0x04, 0x22, 0xaa, 0x9a, 0xc3, 0xd4, 0x6c, 0x4e, 0xd2, 0x82, 0x64, 0x46,
        0x07, 0x9f, 0xaa, 0x09, 0x14, 0xc2, 0xd7, 0x05, 0xd9, 0x8b, 0x02, 0xa2,
        0xb5, 0x12, 0x9c, 0xd1, 0xde, 0x16, 0x4e, 0xb9, 0xcb, 0xd0, 0x83, 0xe8,
        0xa2, 0x50, 0x3c, 0x4e,
    };

    for (int i = 0; i < 32; i++)
        key[i] = (uint8_t)i;

    state[0] = 0x61707865;
    state[1] = 0x3320646e;
    state[2] = 0x79622d32;
    state[3] = 0x6b206574;
    for (int i = 0; i < 8; i++)
        state[4 + i] = le32(&key[i * 4]);
    state[12] = 1; /* counter */
    state[13] = le32(&nonce[0]);
    state[14] = le32(&nonce[4]);
    state[15] = le32(&nonce[8]);

    chacha20_block(out, state);

    printf("RFC 8439 ChaCha20 block vector\n");
    for (int i = 0; i < 16; i++)
    {
        char msg[48];

        snprintf(msg, sizeof(msg), "word %d matches", i);
        CHECK(out[i] == le32(&expected[i * 4]), msg);
    }
}

/* ------------------------------------------------------------------ */
/* DRBG behaviour                                                      */
/* ------------------------------------------------------------------ */

static void fixed_seed(random_state_t *st, uint32_t tweak)
{
    uint32_t key[8];
    const uint32_t nonce[3] = {0x11223344u ^ tweak, 0x55667788u, 0x99aabbccu};

    for (int i = 0; i < 8; i++)
        key[i] = 0x01020304u * (uint32_t)(i + 1) + tweak;
    random_state_seed(st, key, nonce, 1);
}

static void test_determinism(void)
{
    random_state_t a;
    random_state_t b;
    uint8_t out_a[137];
    uint8_t out_b[137];

    fixed_seed(&a, 0);
    fixed_seed(&b, 0);
    random_state_bytes(&a, out_a, sizeof(out_a));
    random_state_bytes(&b, out_b, sizeof(out_b));

    printf("DRBG determinism\n");
    CHECK(memcmp(out_a, out_b, sizeof(out_a)) == 0,
          "same seed produces the same stream");
}

static void test_rekey_changes_stream(void)
{
    random_state_t a;
    random_state_t b;
    uint8_t one[64];
    uint8_t split[64];

    fixed_seed(&a, 0);
    fixed_seed(&b, 0);

    /* a: one 64-byte request.  b: two 32-byte requests (rekey between). */
    random_state_bytes(&a, one, sizeof(one));
    random_state_bytes(&b, split, 32);
    random_state_bytes(&b, split + 32, 32);

    printf("Rekey\n");
    CHECK(memcmp(one, split, sizeof(one)) != 0,
          "rekey changes the following stream");
}

static void test_different_seeds(void)
{
    random_state_t a;
    random_state_t b;
    uint32_t word_a;
    uint32_t word_b;

    fixed_seed(&a, 0);
    fixed_seed(&b, 1);
    random_state_bytes(&a, &word_a, sizeof(word_a));
    random_state_bytes(&b, &word_b, sizeof(word_b));

    printf("Seeds\n");
    CHECK(word_a != word_b, "different seeds produce different output");
}

static void test_lengths(void)
{
    random_state_t st;
    uint8_t buf[4096];
    uint8_t zero[8];
    uint8_t one;
    uint32_t first;
    uint32_t seen[256];

    printf("Lengths\n");

    fixed_seed(&st, 0);
    memset(zero, 0xA5, sizeof(zero));
    random_state_bytes(&st, zero, 0);
    CHECK(zero[0] == 0xA5 && zero[7] == 0xA5, "len 0 writes nothing");

    random_state_bytes(&st, &one, 1);
    CHECK(1, "len 1 completes");

    fixed_seed(&st, 0);
    memset(buf, 0, sizeof(buf));
    random_state_bytes(&st, buf, sizeof(buf));
    CHECK(1, "4 KiB request completes");

    /* No repeat of the first word across many calls (O(n^2), n small). */
    fixed_seed(&st, 0);
    for (int i = 0; i < 256; i++)
        random_state_bytes(&st, &seen[i], sizeof(seen[i]));
    first = 1;
    for (int i = 0; i < 256 && first; i++)
        for (int j = i + 1; j < 256; j++)
            if (seen[i] == seen[j])
            {
                first = 0;
                break;
            }
    CHECK(first, "no repeated first word across 256 calls");
}

int main(void)
{
    test_chacha20_vector();
    test_determinism();
    test_rekey_changes_stream();
    test_different_seeds();
    test_lengths();

    printf("\n%d passed, %d failed\n", tests_passed, tests_failed);
    printf("Note: the kernel spinlock/irqsave path and real entropy "
           "quality are not testable on the host.\n");
    return tests_failed == 0 ? 0 : 1;
}
