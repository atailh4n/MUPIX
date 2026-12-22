// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * kernel/utility/lockdep.c - Per-CPU held-spinlock stack (debug builds).
 *
 * Compiled only when CONFIG_DEBUG is on.  The arch spinlock inlines call
 * lockdep_acquire()/release(); this file keeps the stack out of struct cpu
 * so adding the validator never changes an architecture's per-CPU layout.
 */
#include <kernel/lockdep.h>

#include <kernel/panic.h>

#include <arch/percpu.h>
#include <arch/spinlock.h>

#define LOCKDEP_MAX_CPUS 64
#define LOCKDEP_MAX_HELD 32

static struct spinlock *held[LOCKDEP_MAX_CPUS][LOCKDEP_MAX_HELD];
static uint32_t held_depth[LOCKDEP_MAX_CPUS];

static uint32_t lockdep_cpu(void)
{
    const uint32_t cpu = this_cpu()->index;
    return cpu < LOCKDEP_MAX_CPUS ? cpu : LOCKDEP_MAX_CPUS - 1u;
}

void lockdep_acquire(struct spinlock *lock)
{
    const uint32_t cpu = lockdep_cpu();
    const uint32_t depth = held_depth[cpu];

    if (depth < LOCKDEP_MAX_HELD)
        held[cpu][depth] = lock;
    held_depth[cpu] = depth + 1u;
}

void lockdep_release(struct spinlock *lock)
{
    const uint32_t cpu = lockdep_cpu();

    if (held_depth[cpu] == 0)
        panic("lockdep: spin_unlock without spin_lock");

    const uint32_t depth = --held_depth[cpu];
    if (depth < LOCKDEP_MAX_HELD && held[cpu][depth] != lock)
        panic("lockdep: non-LIFO spin_unlock");
}

void lockdep_assert_no_locks(const char *where)
{
    if (held_depth[lockdep_cpu()] != 0)
        panic(where ? where : "usercopy under spinlock");
}
