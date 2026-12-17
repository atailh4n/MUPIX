/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_STACK_CHK_H
#define KERNEL_STACK_CHK_H

#include <stdint.h>

/*
 * Stack-protector support (kernel side).
 *
 * The guard is defined in kernel/panic.c together with
 * __stack_chk_fail().  The userland has its own definition in
 * libc/src/stack_chk.c; the kernel never links that file.
 *
 * The guard lives in .bss and is therefore zero until the architecture
 * boot path installs it from a timestamp (rdtsc on i386, rdtime on
 * riscv64 once the timer probe proved it usable).  Code that runs before
 * that point is protected by a zero canary, i.e. not protected at all;
 * this is documented in the boot paths.
 */
extern uintptr_t __stack_chk_guard;

/*
 * Mix a 64-bit timestamp into a non-zero uintptr_t canary.
 *
 * Called before the guard exists, so it must not itself depend on it:
 * the function is small, has no local arrays and is always inlined.
 */
static inline __attribute__((always_inline)) uintptr_t stack_chk_mix(uint64_t seed)
{
    uint64_t x = seed ^ (seed >> 33);

    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;

    uintptr_t guard = (uintptr_t)(x ^ (x >> 32));
    if (guard == 0)
        guard = (uintptr_t)0x9e3779b9;
    return guard;
}

#endif /* KERNEL_STACK_CHK_H */
