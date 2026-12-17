// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <arch/memlayout.h>
#include <arch/spinlock.h>

#include <kernel/pmm.h>
#include <kernel/random.h>
#include <kernel/sched.h>

/*
 * Kernel CSPRNG.
 *
 * ChaCha20 (RFC 8439) in counter mode is the keystream generator.  The
 * DRBG state is a key, a nonce and a block counter; every request is
 * followed by a rekey so compromise of the current state does not expose
 * earlier output (backtracking resistance).
 *
 * Entropy: random_init() collects timing jitter from the arch timestamp
 * hook plus a few boot-dependent values and folds everything through the
 * block function into the seed.  This is best-effort boot entropy, not a
 * hardware TRNG; there is no entropy accounting and no blocking.
 */

#define CHACHA_CONST0 0x61707865u /* "expa" */
#define CHACHA_CONST1 0x3320646eu /* "nd 3" */
#define CHACHA_CONST2 0x79622d32u /* "2-by" */
#define CHACHA_CONST3 0x6b206574u /* "te k" */

#define ENTROPY_SAMPLES 256

static inline uint32_t rotl32(uint32_t x, int n)
{
    return (x << n) | (x >> (32 - n));
}

/* One ChaCha quarter round on four state words. */
#define QUARTERROUND(a, b, c, d)                                                \
    do {                                                                       \
        a += b;                                                                \
        d ^= a;                                                                \
        d = rotl32(d, 16);                                                      \
        c += d;                                                                \
        b ^= c;                                                                \
        b = rotl32(b, 12);                                                      \
        a += b;                                                                \
        d ^= a;                                                                \
        d = rotl32(d, 8);                                                       \
        c += d;                                                                \
        b ^= c;                                                                \
        b = rotl32(b, 7);                                                       \
    } while (0)

/* Wipe sensitive cryptographic state on the stack (not optimized away). */
static void wipe_mem(void *ptr, size_t len)
{
    volatile uint8_t *p = (volatile uint8_t *)ptr;

    while (len--)
        *p++ = 0;
    __asm__ volatile("" : : "r"(ptr) : "memory");
}

void chacha20_block(uint32_t out[16], const uint32_t in[16])
{
    uint32_t x[16];

    for (int i = 0; i < 16; i++)
        x[i] = in[i];

    /* Ten double rounds (20 rounds total). */
    for (int i = 0; i < 10; i++)
    {
        /* Column rounds. */
        QUARTERROUND(x[0], x[4], x[8], x[12]);
        QUARTERROUND(x[1], x[5], x[9], x[13]);
        QUARTERROUND(x[2], x[6], x[10], x[14]);
        QUARTERROUND(x[3], x[7], x[11], x[15]);
        /* Diagonal rounds. */
        QUARTERROUND(x[0], x[5], x[10], x[15]);
        QUARTERROUND(x[1], x[6], x[11], x[12]);
        QUARTERROUND(x[2], x[7], x[8], x[13]);
        QUARTERROUND(x[3], x[4], x[9], x[14]);
    }

    for (int i = 0; i < 16; i++)
        out[i] = x[i] + in[i];

    wipe_mem(x, sizeof(x));
}

/* Build the RFC 8439 state words from the DRBG state. */
static void state_words(const random_state_t *st, uint32_t w[16])
{
    w[0] = CHACHA_CONST0;
    w[1] = CHACHA_CONST1;
    w[2] = CHACHA_CONST2;
    w[3] = CHACHA_CONST3;
    for (int i = 0; i < 8; i++)
        w[4 + i] = st->key[i];
    w[12] = st->counter;
    w[13] = st->nonce[0];
    w[14] = st->nonce[1];
    w[15] = st->nonce[2];
}

void random_state_seed(random_state_t *st, const uint32_t key[8],
                       const uint32_t nonce[3], uint32_t counter)
{
    for (int i = 0; i < 8; i++)
        st->key[i] = key[i];
    for (int i = 0; i < 3; i++)
        st->nonce[i] = nonce[i];
    st->counter = counter;
}

/*
 * Rekey from fresh output.  The new key/nonce/counter are a one-way
 * function of the old state and a block the caller never saw, so the
 * previous keystream cannot be recovered from the new state.
 */
static void random_rekey(random_state_t *st)
{
    uint32_t in[16];
    uint32_t out[16];

    state_words(st, in);
    chacha20_block(out, in);

    for (int i = 0; i < 8; i++)
        st->key[i] = out[i];
    for (int i = 0; i < 3; i++)
        st->nonce[i] = out[8 + i];
    st->counter = out[11];

    wipe_mem(in, sizeof(in));
    wipe_mem(out, sizeof(out));
}

void random_state_bytes(random_state_t *st, void *buf, size_t len)
{
    uint8_t *p = buf;
    uint32_t in[16];
    uint32_t out[16];

    if (len == 0)
        return;

    while (len > 0)
    {
        size_t n = len < sizeof(out) ? len : sizeof(out);

        state_words(st, in);
        chacha20_block(out, in);
        st->counter++;

        memcpy(p, out, n);
        p += n;
        len -= n;
    }

    wipe_mem(in, sizeof(in));
    wipe_mem(out, sizeof(out));
    random_rekey(st);
}

/* ------------------------------------------------------------------ */
/* Global generator                                                    */
/* ------------------------------------------------------------------ */

static random_state_t drbg;
static spinlock_t random_lock = SPINLOCK_INIT;
static int random_ready;

/*
 * Fold one 64-bit sample (and its index, for domain separation) into the
 * running key material through the block function: new key/nonce/counter
 * = block(key = old key, nonce = old nonce, counter = old counter,
 * input ^= sample).  Each step depends on the previous output, so the
 * final seed depends on every sample.
 */
static void entropy_mix(uint32_t key[8], uint32_t nonce[3], uint32_t *counter,
                        uint64_t sample, uint32_t index)
{
    uint32_t in[16];
    uint32_t out[16];

    in[0] = CHACHA_CONST0;
    in[1] = CHACHA_CONST1;
    in[2] = CHACHA_CONST2;
    in[3] = CHACHA_CONST3;
    for (int i = 0; i < 8; i++)
        in[4 + i] = key[i];
    in[12] = *counter;
    in[13] = nonce[0];
    in[14] = nonce[1];
    in[15] = nonce[2];

    in[12] ^= (uint32_t)sample;
    in[13] ^= (uint32_t)(sample >> 32);
    in[14] ^= (uint32_t)(sample >> 16);
    in[15] ^= index;

    chacha20_block(out, in);

    for (int i = 0; i < 8; i++)
        key[i] = out[i];
    for (int i = 0; i < 3; i++)
        nonce[i] = out[8 + i];
    *counter = out[11];

    wipe_mem(in, sizeof(in));
    wipe_mem(out, sizeof(out));
}

/*
 * Collect boot entropy.  Timing jitter is the main source; a few values
 * that differ between boots or machines (timer ticks, kernel/initrd base
 * addresses, PMM statistics, stack address) are mixed in as extra input.
 * "initrd/base" is covered by the kernel image base: random_init() runs
 * before the generic boot_info exists, so the initrd address is not
 * available here on i386.
 */
static void random_seed_from_entropy(random_state_t *st)
{
    uint32_t key[8] = {0};
    uint32_t nonce[3] = {0};
    uint32_t counter = 0;

    const pmm_stats_t stats = pmm_get_stats();
    uint32_t local = 0;
    uint64_t extra = (uint64_t)sched_get_ticks();

    extra ^= (uint64_t)(uintptr_t)arch_kernel_phys_start();
    extra ^= (uint64_t)(uintptr_t)arch_kernel_phys_end() << 16;
    extra ^= (uint64_t)(uintptr_t)&local << 32;
    extra ^= (uint64_t)(uintptr_t)st;
    extra ^= (uint64_t)stats.total_frames << 40;
    extra ^= (uint64_t)stats.used_frames << 20;
    extra ^= (uint64_t)stats.free_frames;
    entropy_mix(key, nonce, &counter, extra, 0xFFFFFFFFu);

    for (uint32_t i = 0; i < ENTROPY_SAMPLES; i++)
    {
        uint64_t sample = arch_entropy_sample();

        /*
         * Variable work between samples: the iteration count depends on
         * the sample itself, so the next timestamp lands at a jittery,
         * hard-to-predict point.
         */
        volatile uint32_t work = (uint32_t)(sample & 0x1FF) + 1;
        while (work--)
            sample = sample * 6364136223846793005ULL + 1442695040888963407ULL;

        sample ^= arch_entropy_sample();
        entropy_mix(key, nonce, &counter, sample, i);
    }

    random_state_seed(st, key, nonce, counter);
    wipe_mem(key, sizeof(key));
    wipe_mem(nonce, sizeof(nonce));
    wipe_mem(&counter, sizeof(counter));
}

void random_mix_entropy(uint64_t sample)
{
    static uint32_t mix_seq;
    uint32_t flags;

    spin_lock_irqsave(&random_lock, &flags);
    if (random_ready)
    {
        const uint32_t idx = mix_seq++;
        entropy_mix(drbg.key, drbg.nonce, &drbg.counter,
                    sample ^ arch_entropy_sample(), idx);
    }
    spin_unlock_irqrestore(&random_lock, flags);
}

/* Seed the global state; the caller holds random_lock (or owns boot). */
static void random_init_locked(void)
{
    if (random_ready)
        return;
    random_seed_from_entropy(&drbg);
    random_ready = 1;
}

void random_init(void)
{
    uint32_t flags;

    spin_lock_irqsave(&random_lock, &flags);
    random_init_locked();
    spin_unlock_irqrestore(&random_lock, flags);
}

void random_bytes(void *buf, size_t len)
{
    uint32_t flags;

    spin_lock_irqsave(&random_lock, &flags);
    random_init_locked();
    random_state_bytes(&drbg, buf, len);
    spin_unlock_irqrestore(&random_lock, flags);
}

uint32_t random_u32(void)
{
    uint32_t value;

    random_bytes(&value, sizeof(value));
    return value;
}
