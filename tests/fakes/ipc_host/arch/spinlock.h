// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_SPINLOCK_H
#define ARCH_SPINLOCK_H

#include <stdint.h>
#include <sched.h>

typedef struct spinlock
{
    volatile uint32_t locked;
} spinlock_t;

#define SPINLOCK_INIT { 0 }

static inline void cpu_relax(void)
{
    sched_yield();
}

static inline void spin_lock(spinlock_t *lock)
{
    while (__atomic_exchange_n(&lock->locked, 1u, __ATOMIC_ACQUIRE) != 0u)
    {
        while (__atomic_load_n(&lock->locked, __ATOMIC_RELAXED) != 0u)
            sched_yield();
    }
}

static inline void spin_unlock(spinlock_t *lock)
{
    __atomic_store_n(&lock->locked, 0u, __ATOMIC_RELEASE);
}

static inline int spin_trylock(spinlock_t *lock)
{
    return __atomic_exchange_n(&lock->locked, 1u, __ATOMIC_ACQUIRE) == 0u;
}

static inline void spin_lock_irqsave(spinlock_t *lock, uint32_t *flags)
{
    *flags = 0;
    spin_lock(lock);
}

static inline void spin_unlock_irqrestore(spinlock_t *lock, uint32_t flags)
{
    (void)flags;
    spin_unlock(lock);
}

static inline uint32_t irq_disable_save(void)
{
    return 0;
}

static inline void irq_restore(uint32_t flags)
{
    (void)flags;
}

#endif /* ARCH_SPINLOCK_H */
