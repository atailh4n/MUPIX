// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_SPINLOCK_H
#define ARCH_SPINLOCK_H

#include <stdint.h>

#include <kernel/lockdep.h>

/**
 * Spinlocks (riscv64)
 *
 * Same rules as the i386 implementation: never sleep or switch tasks
 * while holding one, and use spin_lock_irqsave() whenever an interrupt
 * handler on the same hart can take the same lock.
 *
 * Locking is a single amoswap (LR/SC) on the word, with the usual
 * read-only spin while it is held.  Interrupt state is sstatus.SIE; the
 * irqsave variants return it in the low bit of a uint32_t so generic code
 * (which stores flags in uint32_t) is unchanged.
 */

typedef struct spinlock
{
    volatile uint32_t locked;
} spinlock_t;

#define SPINLOCK_INIT { 0 }

static inline void cpu_relax(void)
{
    asm volatile("" ::: "memory");
}

/** spin_lock - Acquire @lock, spinning until it is free. */
static inline void spin_lock(spinlock_t *lock)
{
    while (__atomic_exchange_n(&lock->locked, 1, __ATOMIC_ACQUIRE))
    {
        while (__atomic_load_n(&lock->locked, __ATOMIC_RELAXED))
            cpu_relax();
    }
    lockdep_acquire(lock);
}

/** spin_unlock - Release @lock. */
static inline void spin_unlock(spinlock_t *lock)
{
    lockdep_release(lock);
    __atomic_store_n(&lock->locked, 0, __ATOMIC_RELEASE);
}

/** spin_trylock - Acquire @lock only if it is free.  Returns 1 on success. */
static inline int spin_trylock(spinlock_t *lock)
{
    const int got = __atomic_exchange_n(&lock->locked, 1, __ATOMIC_ACQUIRE) == 0;
    if (got)
        lockdep_acquire(lock);
    return got;
}

/* sstatus.SIE */
#define SSTATUS_SIE_BIT 2u

/** irq_disable_save - Clear SIE, returning the old value (0 or SIE). */
static inline uint32_t irq_disable_save(void)
{
    uintptr_t old;

    asm volatile("csrrc %0, sstatus, %1"
                 : "=r"(old)
                 : "r"((uintptr_t)SSTATUS_SIE_BIT)
                 : "memory");
    return (uint32_t)(old & SSTATUS_SIE_BIT);
}

/** irq_restore - Re-enable SIE if it was set when saved. */
static inline void irq_restore(uint32_t flags)
{
    if (flags & SSTATUS_SIE_BIT)
        asm volatile("csrs sstatus, %0"
                     :
                     : "r"((uintptr_t)SSTATUS_SIE_BIT)
                     : "memory");
}

static inline void spin_lock_irqsave(spinlock_t *lock, uint32_t *flags)
{
    *flags = irq_disable_save();
    spin_lock(lock);
}

static inline void spin_unlock_irqrestore(spinlock_t *lock, uint32_t flags)
{
    spin_unlock(lock);
    irq_restore(flags);
}

#endif // ARCH_SPINLOCK_H
