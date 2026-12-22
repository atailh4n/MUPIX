// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <errno.h>
#include <stdint.h>

/*
 * errno storage and the raw-syscall translation layer.
 *
 * The architecture entry points (libc/src/syscall.c + crt0.asm on i386,
 * libc/src/syscall_riscv.S on riscv64) are named __syscall*_raw and return
 * the kernel's result unchanged.  The public syscall/syscall5/syscall6
 * wrappers below apply the standard translation:
 *
 *   raw result in [-4095, -1] -> errno = -result, return -1
 *   anything else             -> return it unchanged
 *
 * The range check is what distinguishes an error from a legitimate
 * negative-looking success value (a handle with the generation bit set).
 * Values below -4095 are never produced by the kernel, so they pass
 * through as-is.
 *
 * Per-thread errno storage backed by a small lock-free TID-indexed table
 * queried through __syscall_raw(SYS_GETTID).  This works uniformly across
 * i386, amd64 and riscv64 — even for threads spawned without CLONE_SETTLS
 * — and never disturbs raw TLS test areas (%gs:0, %fs:0, tp).
 */

extern uintptr_t __syscall_raw(uintptr_t num, uintptr_t a, uintptr_t b,
                               uintptr_t c);
extern uintptr_t __syscall5_raw(uintptr_t num, uintptr_t a, uintptr_t b,
                                uintptr_t c, uintptr_t d, uintptr_t e);
extern uintptr_t __syscall6_raw(uintptr_t num, uintptr_t a, uintptr_t b,
                                uintptr_t c, uintptr_t d, uintptr_t e,
                                uintptr_t f);

#define SYS_GETTID_NUM 60u
#define ERRNO_SLOTS    128u
#define ERRNO_MAX      4095

typedef struct errno_slot
{
    uintptr_t tid;
    int value;
} errno_slot_t;

static errno_slot_t errno_slots[ERRNO_SLOTS];
static uint32_t errno_evict_cursor;
static int errno_fallback;

int *__errno_location(void)
{
    const uintptr_t tid = __syscall_raw(SYS_GETTID_NUM, 0, 0, 0);
    if (tid == 0 || (intptr_t)tid < 0)
        return &errno_fallback;

    const uint32_t start = (uint32_t)((tid * 2654435761u) & (ERRNO_SLOTS - 1u));

    /* Fast path: find our existing slot or claim an empty one atomically. */
    for (uint32_t i = 0; i < ERRNO_SLOTS; i++)
    {
        const uint32_t idx = (start + i) & (ERRNO_SLOTS - 1u);
        uintptr_t cur = __atomic_load_n(&errno_slots[idx].tid, __ATOMIC_ACQUIRE);
        if (cur == tid)
            return &errno_slots[idx].value;
        if (cur == 0)
        {
            uintptr_t expected = 0;
            if (__atomic_compare_exchange_n(&errno_slots[idx].tid, &expected,
                                            tid, 0, __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE))
            {
                errno_slots[idx].value = 0;
                return &errno_slots[idx].value;
            }
            if (expected == tid)
                return &errno_slots[idx].value;
        }
    }

    /* Table full (>128 distinct tids in one process): recycle one slot. */
    const uint32_t victim =
        __atomic_fetch_add(&errno_evict_cursor, 1, __ATOMIC_RELAXED) &
        (ERRNO_SLOTS - 1u);
    __atomic_store_n(&errno_slots[victim].tid, tid, __ATOMIC_RELEASE);
    errno_slots[victim].value = 0;
    return &errno_slots[victim].value;
}

static uintptr_t errno_wrap(uintptr_t ret)
{
    const intptr_t result = (intptr_t)ret;

    if (result < 0 && result >= -ERRNO_MAX)
    {
        *__errno_location() = (int)-result;
        return (uintptr_t)-1;
    }

    return ret;
}

uintptr_t syscall(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c)
{
    return errno_wrap(__syscall_raw(num, a, b, c));
}

uintptr_t syscall5(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c,
                   uintptr_t d, uintptr_t e)
{
    return errno_wrap(__syscall5_raw(num, a, b, c, d, e));
}

uintptr_t syscall6(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c,
                   uintptr_t d, uintptr_t e, uintptr_t f)
{
    return errno_wrap(__syscall6_raw(num, a, b, c, d, e, f));
}
