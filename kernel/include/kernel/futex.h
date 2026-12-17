/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_FUTEX_H
#define KERNEL_FUTEX_H

#include <stdint.h>

/**
 * Futexes - the kernel half of user-space locks (kernel/ipc/futex.c).
 *
 * A futex is a 32-bit word in user memory plus a kernel wait queue.  The
 * word itself carries the state (a lock value, a sequence number, a tid);
 * the kernel only provides "sleep while the word still has value V" and
 * "wake up to N sleepers", both atomic with respect to the word.
 *
 * KEYING
 *
 *   Wait queues are keyed by the PHYSICAL address of the word, not by its
 *   virtual address: the physical page frame plus the offset inside the
 *   page.  Two threads of one process, a process and its shm peer, or any
 *   other tasks that map the same frame -- at whatever virtual address --
 *   therefore meet on the same key.  The address is translated through
 *   the caller's page tables (paging_user_page_phys); a page that is not
 *   mapped (or not user-accessible) is -EFAULT.
 *
 *   This also gives Linux's fork semantics for free: a fork eagerly
 *   copies the address space, so the child's private pages are different
 *   frames and its futexes no longer alias the parent's.  Shared frames
 *   (CLONE_THREAD, shm) do alias.
 *
 *   The caller must keep the word mapped while it waits or wakes: the
 *   kernel holds no reference on the mapping (there is no mmap lock in
 *   this kernel yet).
 *
 * ABI (syscall 63)
 *
 *   futex(uaddr, op, val, timeout, uaddr2, val3)
 *
 *   This is Linux's argument order.  Only uaddr, op, val, timeout and
 *   val3 are used; uaddr2 is reserved for the unsupported requeue
 *   operations.  For FUTEX_WAIT_BITSET/FUTEX_WAKE_BITSET the bitset is
 *   @val3 (the sixth argument), exactly where Linux puts it -- musl
 *   depends on that.
 *
 * OPERATIONS
 *
 *   FUTEX_WAIT (0)
 *       If *uaddr != val return -EAGAIN immediately.  Otherwise block
 *       until woken (return 0) or until the relative timeout expires
 *       (-ETIMEDOUT).  The timeout argument is NULL or a pointer to
 *       struct futex_timespec.
 *
 *   FUTEX_WAKE (1)
 *       Wake at most val waiters, return how many were woken.
 *
 *   FUTEX_WAIT_BITSET (9)
 *       Like WAIT, but the waiter only matches a WAKE_BITSET whose
 *       bitset intersects its own (val3, must be non-zero).  The timeout
 *       is ABSOLUTE, measured on the monotonic 100 Hz scheduler tick
 *       clock (sched_get_ticks()), never on CLOCK_REALTIME (the
 *       FUTEX_CLOCK_REALTIME flag is not supported).
 *
 *   FUTEX_WAKE_BITSET (10)
 *       Wake at most val waiters whose bitset intersects val3 (must be
 *       non-zero).
 *
 *   FUTEX_REQUEUE (3)
 *       Wake up to val waiters on uaddr, then move up to the timeout
 *       argument (Linux's val2) remaining waiters to uaddr2's queue.
 *       Returns the number woken.  This is an extension beyond the
 *       original TH2 scope: musl's private condition variables use it to
 *       hand a waiter from the cv barrier to the mutex, and its fallback
 *       for kernels without REQUEUE does not actually wake anybody.
 *
 *   FUTEX_PRIVATE_FLAG (128) is accepted and treated exactly like the
 *   shared form -- the physical key already covers both.
 *
 *   FUTEX_CLOCK_REALTIME (256) and every other operation (FD,
 *   CMP_REQUEUE, WAKE_OP, PI, ...) are not supported: -EINVAL for unknown
 *   flag bits, -ENOSYS for unknown operations.
 *
 * TIMEOUT LAYOUT
 *
 *   struct futex_timespec is two 64-bit fields in Linux order:
 *
 *       offset 0: int64_t sec
 *       offset 8: int64_t nsec
 *       size 16
 *
 *   Both fields are 8 bytes on BOTH architectures (this is the Linux LP64
 *   layout; i386 Linux would use 32-bit longs, MUPIX does not).  nsec must
 *   be in [0, 1e9).  It is converted to scheduler ticks at 100 Hz,
 *   rounding sub-tick values up; a zero relative timeout returns
 *   -ETIMEDOUT immediately.
 *
 * ROBUST LISTS
 *
 *   FUTEX_LOCK_PI and the robust-list handshake (set_robust_list) are NOT
 *   implemented.  A process that dies while holding a futex-based lock
 *   leaves it locked; there is no owner-death cleanup.
 */

#define FUTEX_WAIT        0
#define FUTEX_WAKE        1
#define FUTEX_REQUEUE     3
#define FUTEX_WAIT_BITSET 9
#define FUTEX_WAKE_BITSET 10

#define FUTEX_PRIVATE_FLAG 128
#define FUTEX_CLOCK_REALTIME 256

/* Match any waiter (the implicit bitset of FUTEX_WAIT/FUTEX_WAKE). */
#define FUTEX_BITSET_MATCH_ANY 0xffffffffu

/* The scheduler tick rate; the timeout conversion uses it. */
#define FUTEX_HZ 100u

/* Timeout argument layout (see above).  Offsets are the same on both
 * architectures. */
struct futex_timespec
{
    int64_t sec;
    int64_t nsec;
};

/**
 * futex_syscall - Syscall 63 body
 *
 * The syscall layer passes the six machine words straight through; see
 * the ABI description above for their meaning.
 */
intptr_t futex_syscall(uintptr_t uaddr, uintptr_t op, uintptr_t val,
                       uintptr_t timeout, uintptr_t uaddr2, uintptr_t val3);

/**
 * futex_wake_user - Wake up to @nr waiters on the word at @uaddr
 *
 * Computes the physical key in the current address space and wakes
 * matching waiters.  Used by the CLONE_CHILD_CLEARTID path (thread exit and
 * exec) after the tid word has been cleared.  A NULL or unmapped address is
 * silently ignored: exit cannot report an error.
 */
void futex_wake_user(int *uaddr, int nr);

/**
 * futex_clear_tid - Zero *@uaddr and wake its waiters
 *
 * The CLONE_CHILD_CLEARTID/set_tid_address exit protocol: the word is
 * cleared first, then the waiters are woken, so a joiner that loses the
 * race re-checks the word and sees 0 instead of sleeping forever.  A NULL
 * pointer is a no-op; an unmapped one only skips the wake (the clear
 * itself fails silently).
 */
void futex_clear_tid(int *uaddr);

#endif /* KERNEL_FUTEX_H */
