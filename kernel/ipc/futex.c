// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/futex.h>

#include <kernel/errno.h>
#include <kernel/sched.h>
#include <kernel/syscall.h>

#include <arch/paging.h>
#include <arch/spinlock.h>

#include <string.h>

/*
 * Futexes (kernel/include/kernel/futex.h).
 *
 * A fixed hash table of wait queues, one irqsave spinlock per bucket.  The
 * key is the physical address of the futex word (page frame + offset), so
 * threads sharing an address space and processes sharing an shm mapping
 * meet on the same bucket no matter which virtual address they use.
 *
 * LOCKING
 *
 *   bucket lock -> sched_state_lock
 *
 * The futex path reads the word first (usercopy is never done under a
 * spinlock), takes the bucket lock, enqueues the caller on the bucket's
 * wait queue (the scheduler takes its own lock inside), releases the
 * bucket lock, and re-checks the word.  The re-check closes the
 * check-then-enqueue race: a waker that ran in between could not have
 * found us, so a changed word retracts the wait instead of sleeping
 * through the wake.  The timer tick never takes a bucket lock: it removes timed-out
 * tasks from the wait queue under sched_state_lock only.  A futex waker
 * takes the bucket lock and then the scheduler lock to pop and wake
 * waiters.  No path takes them in the other order.
 */

#define FUTEX_BUCKETS 64

typedef struct futex_bucket
{
    spinlock_t lock;
    wait_queue_t waiters;
} futex_bucket_t;

/*
 * statically zero-initialized: SPINLOCK_INIT is 0 and WAIT_QUEUE_INIT is
 * { NULL, NULL }, so no futex_init() is needed in the boot flow.
 */
static futex_bucket_t futex_table[FUTEX_BUCKETS];

/* Physical word address -> bucket.  Mix the page and offset bits so words
 * at the same offset in different pages do not all collide. */
static uint32_t futex_hash(uintptr_t key)
{
    uintptr_t h = key >> 2;

    h ^= h >> 6;
    h ^= h >> 12;
    return (uint32_t)(h & (FUTEX_BUCKETS - 1));
}

/* Translate the word's page and build the physical key. */
static int futex_key(uintptr_t uaddr, uintptr_t *key)
{
    phys_addr_t pa;

    if (!paging_user_page_phys(uaddr, &pa))
        return -EFAULT;

    *key = ((uintptr_t)pa & ~(uintptr_t)0xFFF) | (uaddr & 0xFFF);
    return 0;
}

/* struct futex_timespec -> scheduler ticks (100 Hz), rounded up. */
static uint32_t futex_ticks(const struct futex_timespec *ts)
{
    uint64_t ticks;

    if (ts->sec > (int64_t)(0x7fffffffu / FUTEX_HZ))
        return 0x7fffffffu;

    ticks = (uint64_t)ts->sec * FUTEX_HZ;
    /*
     * Round the sub-second part up, one tick is 1e9/FUTEX_HZ ns.  The
     * addition is kept in 32 bits on purpose: nsec < 1e9 and the
     * dividend < 1e9 + 1e7 fits, so no 64-bit division builtin is
     * needed on i386.
     */
    ticks += ((uint32_t)ts->nsec + (1000000000u / FUTEX_HZ) - 1u) /
             (1000000000u / FUTEX_HZ);

    if (ticks > 0x7fffffffu)
        ticks = 0x7fffffffu;
    return (uint32_t)ticks;
}

static int futex_read_timeout(uintptr_t uaddr, struct futex_timespec *ts)
{
    if (copy_from_user(ts, (const void *)uaddr, sizeof(*ts)) < 0)
        return -EFAULT;

    if (ts->sec < 0 || ts->nsec < 0 || ts->nsec >= 1000000000ll)
        return -EINVAL;

    return 0;
}

/* Common WAIT/WAIT_BITSET.  @absolute selects the WAIT_BITSET deadline
 * semantics (absolute tick count instead of a relative duration). */
static int futex_wait(uintptr_t uaddr, uint32_t val, uintptr_t timeout_uaddr,
                      uint32_t bitset, int absolute)
{
    struct futex_timespec ts;
    uint32_t ticks = 0;
    const int timed = timeout_uaddr != 0;
    futex_bucket_t *bucket;
    sched_task_t *cur;
    uintptr_t key;
    uint32_t word;
    uint32_t flags;
    int ret;

    /* The ABI is a 32-bit word: require natural alignment (Linux does). */
    if ((uaddr & 3u) != 0)
        return -EINVAL;
    if (bitset == 0)
        return -EINVAL;
    if (!paging_user_range_ok(uaddr, sizeof(word), false))
        return -EFAULT;

    ret = futex_key(uaddr, &key);
    if (ret < 0)
        return ret;

    if (timed)
    {
        ret = futex_read_timeout(timeout_uaddr, &ts);
        if (ret < 0)
            return ret;
        ticks = futex_ticks(&ts);
    }

    bucket = &futex_table[futex_hash(key)];

    /*
     * Read the word before taking the bucket lock: copy_from_user() must
     * never run under a spinlock (kernel/lockdep.h).  The fast-path
     * mismatch is still decided here; the post-enqueue re-check below
     * restores the check-then-enqueue atomicity.
     */
    if (copy_from_user(&word, (const void *)uaddr, sizeof(word)) < 0)
        return -EFAULT;

    if (word != val)
        return -EAGAIN;

    spin_lock_irqsave(&bucket->lock, &flags);

    if (timed)
    {
        if (absolute)
        {
            const uint32_t now = (uint32_t)sched_get_ticks();

            /* Past deadline: report it without blocking. */
            if ((int32_t)(ticks - now) <= 0)
            {
                spin_unlock_irqrestore(&bucket->lock, flags);
                return -ETIMEDOUT;
            }
            ticks -= now;
        }
        else if (ticks == 0)
        {
            spin_unlock_irqrestore(&bucket->lock, flags);
            return -ETIMEDOUT;
        }
    }

    cur = sched_get_current();
    if (!cur)
    {
        spin_unlock_irqrestore(&bucket->lock, flags);
        return -ESRCH;
    }

    cur->wait_bitset = bitset;
    cur->wait_key = key;
    if (timed)
        sched_block_timeout(&bucket->waiters, ticks);
    else
        sched_block_prepare(&bucket->waiters);

    spin_unlock_irqrestore(&bucket->lock, flags);

    /*
     * Re-check after enqueueing.  A waker that ran between the first read
     * and the enqueue could not have found us; if the word changed we must
     * retract the wait.  sched_wq_remove_wake() is a no-op when a waker was
     * faster and already removed us (its status wins).
     */
    uint32_t recheck;
    if (copy_from_user(&recheck, (const void *)uaddr, sizeof(recheck)) < 0)
        (void)sched_wq_remove_wake(&bucket->waiters, cur, -EFAULT);
    else if (recheck != word)
        (void)sched_wq_remove_wake(&bucket->waiters, cur, -EAGAIN);

    return sched_block_finish();
}

static int futex_wake(uintptr_t uaddr, uint32_t nr, uint32_t bitset)
{
    futex_bucket_t *bucket;
    uintptr_t key;
    uint32_t flags;
    int ret;
    int woken;

    if ((uaddr & 3u) != 0)
        return -EINVAL;

    ret = futex_key(uaddr, &key);
    if (ret < 0)
        return ret;

    if (nr > 0x7fffffffu)
        nr = 0x7fffffffu;

    bucket = &futex_table[futex_hash(key)];

    spin_lock_irqsave(&bucket->lock, &flags);
    woken = sched_wq_wake_matching(&bucket->waiters, key, bitset, (int)nr, 0);
    spin_unlock_irqrestore(&bucket->lock, flags);

    return woken;
}

/*
 * FUTEX_REQUEUE: wake @nr_wake waiters on @uaddr, then move @nr_requeue of
 * the rest to @uaddr2's bucket.  Two bucket locks are needed when the words
 * hash differently; they are taken in table order so two concurrent
 * requeues can never deadlock on each other.
 */
static int futex_requeue(uintptr_t uaddr, uint32_t nr_wake,
                         uint32_t nr_requeue, uintptr_t uaddr2)
{
    futex_bucket_t *b1;
    futex_bucket_t *b2;
    uintptr_t key1;
    uintptr_t key2;
    uint32_t flags1;
    uint32_t flags2;
    int woken;

    if ((uaddr & 3u) != 0 || (uaddr2 & 3u) != 0)
        return -EINVAL;

    if (nr_wake > 0x7fffffffu)
        nr_wake = 0x7fffffffu;
    if (nr_requeue > 0x7fffffffu)
        nr_requeue = 0x7fffffffu;

    if (futex_key(uaddr, &key1) < 0 || futex_key(uaddr2, &key2) < 0)
        return -EFAULT;

    b1 = &futex_table[futex_hash(key1)];
    b2 = &futex_table[futex_hash(key2)];

    if (b1 == b2)
    {
        spin_lock_irqsave(&b1->lock, &flags1);
        woken = sched_wq_wake_matching(&b1->waiters, key1,
                                       FUTEX_BITSET_MATCH_ANY,
                                       (int)nr_wake, 0);
        /* Same queue: only the wait key changes, the tasks stay put. */
        sched_wq_requeue(&b1->waiters, &b1->waiters, key1, key2,
                         (int)nr_requeue);
        spin_unlock_irqrestore(&b1->lock, flags1);
        return woken;
    }

    if (b1 < b2)
    {
        spin_lock_irqsave(&b1->lock, &flags1);
        spin_lock_irqsave(&b2->lock, &flags2);
    }
    else
    {
        spin_lock_irqsave(&b2->lock, &flags2);
        spin_lock_irqsave(&b1->lock, &flags1);
    }

    woken = sched_wq_wake_matching(&b1->waiters, key1,
                                   FUTEX_BITSET_MATCH_ANY,
                                   (int)nr_wake, 0);
    sched_wq_requeue(&b1->waiters, &b2->waiters, key1, key2,
                     (int)nr_requeue);

    if (b1 < b2)
    {
        spin_unlock_irqrestore(&b2->lock, flags2);
        spin_unlock_irqrestore(&b1->lock, flags1);
    }
    else
    {
        spin_unlock_irqrestore(&b1->lock, flags1);
        spin_unlock_irqrestore(&b2->lock, flags2);
    }

    return woken;
}

void futex_wake_user(int *uaddr, int nr)
{
    uintptr_t key;
    futex_bucket_t *bucket;
    uint32_t flags;

    if (!uaddr || nr <= 0)
        return;

    /* An unmapped word has no waiters we could identify: silent no-op. */
    if (futex_key((uintptr_t)uaddr, &key) < 0)
        return;

    bucket = &futex_table[futex_hash(key)];

    spin_lock_irqsave(&bucket->lock, &flags);
    sched_wq_wake_matching(&bucket->waiters, key, FUTEX_BITSET_MATCH_ANY, nr,
                           0);
    spin_unlock_irqrestore(&bucket->lock, flags);
}

void futex_clear_tid(int *uaddr)
{
    int zero = 0;

    if (!uaddr)
        return;

    /*
     * Clear first, then wake: a joiner that misses the wake re-reads the
     * word and sees 0 instead of blocking forever.  Only wake if the
     * store succeeded -- an unmapped word was not cleared.
     */
    if (copy_to_user(uaddr, &zero, sizeof(zero)) == 0)
        futex_wake_user(uaddr, 1);
}

intptr_t futex_syscall(uintptr_t uaddr, uintptr_t op, uintptr_t val,
                       uintptr_t timeout, uintptr_t uaddr2, uintptr_t val3)
{
    const uint32_t flags = (uint32_t)op & ~0x7fu;
    const uint32_t cmd = (uint32_t)op & 0x7fu;

    (void)uaddr2; /* only the unsupported requeue operations use it */

    /* PRIVATE is accepted (the physical key is already private-aware);
     * CLOCK_REALTIME and any other flag bit are not supported. */
    if (flags & ~(uint32_t)FUTEX_PRIVATE_FLAG)
        return -EINVAL;

    switch (cmd)
    {
        case FUTEX_WAIT:
            return futex_wait(uaddr, (uint32_t)val, timeout,
                              FUTEX_BITSET_MATCH_ANY, 0);

        case FUTEX_WAKE:
            return futex_wake(uaddr, (uint32_t)val, FUTEX_BITSET_MATCH_ANY);

        case FUTEX_REQUEUE:
            /* Linux passes val2 in the timeout argument. */
            return futex_requeue(uaddr, (uint32_t)val, (uint32_t)timeout,
                                 uaddr2);

        case FUTEX_WAIT_BITSET:
            return futex_wait(uaddr, (uint32_t)val, timeout, (uint32_t)val3,
                              1);

        case FUTEX_WAKE_BITSET:
            if ((uint32_t)val3 == 0)
                return -EINVAL;
            return futex_wake(uaddr, (uint32_t)val, (uint32_t)val3);

        default:
            return -ENOSYS;
    }
}
