// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_SPINLOCK_H
#define ARCH_SPINLOCK_H

#include <stdint.h>

#include <kernel/lockdep.h>

/**
 * SMP spinlocks (amd64)
 */

typedef struct spinlock
{
    volatile uint32_t locked;
} spinlock_t;

#define SPINLOCK_INIT { 0 }

static inline void cpu_relax(void)
{
    __asm__ volatile("pause" ::: "memory");
}

static inline void spin_lock(spinlock_t *lock)
{
    while (1)
    {
        uint8_t busy;
        __asm__ volatile("lock btsl $0, %1\n\t"
                         "setc %0"
                         : "=q"(busy), "+m"(lock->locked)
                         :
                         : "memory", "cc");
        if (!busy)
        {
            lockdep_acquire(lock);
            return;
        }

        while (__atomic_load_n(&lock->locked, __ATOMIC_RELAXED))
            __asm__ volatile("pause");
    }
}

static inline void spin_unlock(spinlock_t *lock)
{
    lockdep_release(lock);
    __atomic_store_n(&lock->locked, 0, __ATOMIC_RELEASE);
}

static inline int spin_trylock(spinlock_t *lock)
{
    uint8_t busy;
    __asm__ volatile("lock btsl $0, %1\n\t"
                     "setc %0"
                     : "=q"(busy), "+m"(lock->locked)
                     :
                     : "memory", "cc");
    return !busy;
}

static inline void spin_lock_irqsave(spinlock_t *lock, uint32_t *flags)
{
#if defined(__linux__)
    *flags = 0;
#else
    uint64_t rflags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(rflags) : : "memory");
    *flags = (uint32_t)rflags;
#endif
    spin_lock(lock);
}

static inline void spin_unlock_irqrestore(spinlock_t *lock, uint32_t flags)
{
    spin_unlock(lock);
#if !defined(__linux__)
    if (flags & 0x200u)
        __asm__ volatile("sti" ::: "memory");
#else
    (void)flags;
#endif
}

static inline uint32_t irq_disable_save(void)
{
#if defined(__linux__)
    return 0;
#else
    uint64_t rflags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(rflags) : : "memory");
    return (uint32_t)rflags;
#endif
}

static inline void irq_restore(uint32_t flags)
{
#if !defined(__linux__)
    if (flags & 0x200u)
        __asm__ volatile("sti" ::: "memory");
#else
    (void)flags;
#endif
}

#endif /* ARCH_SPINLOCK_H */
