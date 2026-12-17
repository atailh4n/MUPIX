// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdint.h>

/**
 * 64-bit division helpers for 32-bit targets.
 *
 * The i386 has no 64-bit division instruction, so the compiler lowers
 * `uint64_t / uint64_t` to calls of the compiler-rt builtins below.  The
 * freestanding kernel links no compiler runtime, so they must exist here
 * or the link fails with "undefined symbol: __udivdi3".
 *
 * Whether a given expression is lowered to a call depends on the
 * compiler version (a division by a constant may be strength-reduced to
 * a multiply-high), which is exactly why this file exists: the same code
 * must link on every clang.
 *
 * The algorithm is the textbook shift-and-subtract long division; it
 * uses only shifts, compares and subtraction, so it cannot recurse into
 * itself.  On riscv64 (M extension) these functions are never referenced
 * and are not part of that build.
 */

static uint64_t udivmod64(uint64_t num, uint64_t den, uint64_t *rem)
{
    uint64_t quot = 0;
    uint64_t r = 0;

    if (den == 0)
    {
        /* No caller should divide by zero; return a defined value. */
        if (rem)
            *rem = 0;
        return 0;
    }

    for (int i = 63; i >= 0; i--)
    {
        r = (r << 1) | ((num >> i) & 1u);
        if (r >= den)
        {
            r -= den;
            quot |= (uint64_t)1 << i;
        }
    }

    if (rem)
        *rem = r;
    return quot;
}

uint64_t __udivdi3(uint64_t num, uint64_t den)
{
    return udivmod64(num, den, 0);
}

uint64_t __umoddi3(uint64_t num, uint64_t den)
{
    uint64_t rem;
    (void)udivmod64(num, den, &rem);
    return rem;
}

int64_t __divdi3(int64_t num, int64_t den)
{
    const int neg = (num < 0) != (den < 0);
    uint64_t un = (num < 0) ? (uint64_t)0 - (uint64_t)num : (uint64_t)num;
    uint64_t ud = (den < 0) ? (uint64_t)0 - (uint64_t)den : (uint64_t)den;
    uint64_t q = udivmod64(un, ud, 0);

    return neg ? -(int64_t)q : (int64_t)q;
}

int64_t __moddi3(int64_t num, int64_t den)
{
    const int neg = num < 0;
    uint64_t un = (num < 0) ? (uint64_t)0 - (uint64_t)num : (uint64_t)num;
    uint64_t ud = (den < 0) ? (uint64_t)0 - (uint64_t)den : (uint64_t)den;
    uint64_t r;

    (void)udivmod64(un, ud, &r);
    return neg ? -(int64_t)r : (int64_t)r;
}
