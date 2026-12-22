// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_SPINLOCK_H
#define ARCH_SPINLOCK_H

#include <stdint.h>

#include <kernel/lockdep.h>

/**
 * SMP spinlocks (i386)
 *
 * RULES
 *  - Never sleep, block, task-switch or call the scheduler while holding a
 *    lock: the holder must make progress on the CPU it is spinning on.
 *  - A lock that can be taken both by normal context and by an interrupt
 *    handler on the SAME CPU MUST be taken with spin_lock_irqsave().
 *    spin_lock() alone would deadlock: the handler interrupts the holder.
 *  - Lock ordering is part of the design: never take locks in the reverse
 *    of the documented order (see each subsystem).  When two CPUs want two
 *    locks, a global order makes a cycle impossible.
 *  - A lock protects a data structure, not "a piece of code": every access
 *    to the protected fields, from every context, takes it.
 *
 * Relaxation uses PAUSE (rep; nop on older cores) so the spinning core
 * does not hammer the cache line while the owner is working.
 */

typedef struct spinlock
{
    volatile uint32_t locked;
} spinlock_t;

#define SPINLOCK_INIT { 0 }

/*
 * Relaxation hint for spin and device-poll loops: PAUSE (rep nop on
 * pre-SSE2 cores) de-pipelines the loop and saves power.  It is legal in
 * ring 0 and in host-side tests (x86-64 user space), and has no memory
 * side effects of its own - callers that need ordering use a fence.
 */
static inline void cpu_relax(void)
{
    __asm__ volatile("pause" ::: "memory");
}

/** spin_lock - Acquire @lock, spinning until it is free. */
static inline void spin_lock(spinlock_t *lock)
{
    while (1)
    {
        /*
         * lock bts sets CF to the bit's previous value: CF == 0 means we
         * were the one who set it (the lock was free).  The memory
         * operand's address is the compiler's business -- never assume a
         * particular register here.
         */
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

        /* Contended: read-only spin until the cache line looks free. */
        while (__atomic_load_n(&lock->locked, __ATOMIC_RELAXED))
            __asm__ volatile("pause");
    }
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
    uint8_t busy;
    __asm__ volatile("lock btsl $0, %1\n\t"
                     "setc %0"
                     : "=q"(busy), "+m"(lock->locked)
                     :
                     : "memory", "cc");
    return !busy;
}

/*
 * Interrupt-safe variants.  EFLAGS is saved verbatim (never assume
 * interrupts were on) and restored only after the lock is released.
 *
 * Host-side unit tests compile this i386 header for x86-64 userspace,
 * where cli/sti are privileged.  There the interrupt mask is a no-op: the
 * lock algorithm itself is identical and that is what the tests exercise.
 */
static inline void spin_lock_irqsave(spinlock_t *lock, uint32_t *flags)
{
#if defined(__x86_64__)
    *flags = 0;
#else
    uint32_t f;
    __asm__ volatile("pushfl; popl %0; cli" : "=r"(f) : : "memory");
    *flags = f;
#endif
    spin_lock(lock);
}

static inline void spin_unlock_irqrestore(spinlock_t *lock, uint32_t flags)
{
    spin_unlock(lock);
#if !defined(__x86_64__)
    if (flags & 0x200u) /* IF was set */
        __asm__ volatile("sti" ::: "memory");
#else
    (void)flags;
#endif
}

/** irq_disable_save - Disable interrupts, returning the old EFLAGS. */
static inline uint32_t irq_disable_save(void)
{
#if defined(__x86_64__)
    return 0;
#else
    uint32_t f;
    __asm__ volatile("pushfl; popl %0; cli" : "=r"(f) : : "memory");
    return f;
#endif
}

/** irq_restore - Restore EFLAGS saved by irq_disable_save(). */
static inline void irq_restore(uint32_t flags)
{
#if !defined(__x86_64__)
    if (flags & 0x200u)
        __asm__ volatile("sti" ::: "memory");
#else
    (void)flags;
#endif
}

#endif // ARCH_SPINLOCK_H
