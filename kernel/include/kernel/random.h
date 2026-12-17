/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_RANDOM_H
#define KERNEL_RANDOM_H

#include <stddef.h>
#include <stdint.h>

/**
 * Kernel entropy pool and ChaCha20-based CSPRNG.
 *
 * This is a best-effort software DRBG seeded from boot timing jitter; it
 * is NOT a hardware true random number generator and there is no entropy
 * accounting or blocking yet.  random_init() never fails: it always
 * produces a usable state, even when the samples are poor.
 *
 * The block function is the ChaCha20 block from RFC 8439: a 16-word state
 * (four constants, eight key words, one counter word, three nonce words)
 * expanded by ten double rounds.  It is exposed so a host test can check
 * it against the RFC test vector.
 */

/** ChaCha20 block: 16-word state @in -> 16 words of keystream @out. */
void chacha20_block(uint32_t out[16], const uint32_t in[16]);

/**
 * DRBG state: key, nonce and block counter.  Exposed so the host test can
 * drive the generator with a fixed seed; the kernel itself only touches
 * the global instance through random_bytes().
 */
typedef struct random_state
{
    uint32_t key[8];
    uint32_t nonce[3];
    uint32_t counter;
} random_state_t;

/** Seed a DRBG state explicitly (tests, and internal reseeding). */
void random_state_seed(random_state_t *st, const uint32_t key[8],
                       const uint32_t nonce[3], uint32_t counter);

/**
 * Generate @len bytes from @st and rekey the state afterwards.
 *
 * Rekeying derives the next key from fresh keystream, so an attacker who
 * learns the current state cannot run the generator backwards to recover
 * earlier output (backtracking resistance).  A zero-length request does
 * nothing.
 */
void random_state_bytes(random_state_t *st, void *buf, size_t len);

/**
 * Seed the global generator from boot entropy.
 *
 * Idempotent-safe: the first call seeds the state, later calls do
 * nothing.  Called once from the architecture boot path (see
 * arch_init() on i386 and higher_half_main() on riscv64) after the
 * console, scheduler and PMM exist.
 */
void random_init(void);

/** Fill @buf with @len random bytes from the global generator. */
void random_bytes(void *buf, size_t len);

/** One random 32-bit word (convenience wrapper around random_bytes). */
uint32_t random_u32(void);

/** Mix an additional runtime entropy sample into the global DRBG state. */
void random_mix_entropy(uint64_t sample);

/**
 * Arch entropy hook: one cheap, jittery timestamp sample.
 *
 * rdtsc on i386, rdtime on riscv64.  Host tests stub this.
 */
uint64_t arch_entropy_sample(void);

#endif /* KERNEL_RANDOM_H */
