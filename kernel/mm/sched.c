// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include "kernel/sched.h"
#include <cred.h>
#include <kernel/audit.h>
#include <kernel/errno.h>
#include <kernel/futex.h>
#include <kernel/ipc.h>
#include <kernel/kmalloc.h>
#include <kernel/object.h>
#include <kernel/panic.h>
#include <kernel/shmem.h>
#include <arch/paging.h>
#include <arch/percpu.h>
#include <arch/spinlock.h>
#include <arch/task.h>
#include <arch/tls.h>
#include <kernel/console.h>
#include <kernel/syscall.h>
#include <kernel/time.h>
#include <string.h>

/**
 * SCHED Implementation - SMP round-robin scheduler
 *
 * One run queue per CPU (struct cpu in arch/percpu.h), an idle task per
 * CPU, and a global sleep list.  A task is on at most one CPU at a time
 * (on_cpu = cpu index + 1) and is never queued while on_cpu is set.
 *
 * LOCKING
 *  sched_state_lock (irqsave) protects the global task list, the sleep
 *  list and every on_cpu/state transition.  The per-CPU queue_lock
 *  protects one run queue.  Order is always
 *      sched_state_lock -> queue_lock
 *  and sched_schedule() takes only queue_lock (one at a time, never two).
 *
 * FINISH SWITCH
 *  The outgoing task is enqueued by the task that runs next, AFTER the
 *  switch, via sched_finish_switch().  A new task calls the same helper
 *  at the start of task_bootstrap().  This is what makes it impossible
 *  for another CPU to pick up a task that is still executing here.
 *
 * REAP ORDERING
 *  A zombie is only destroyed when on_cpu == 0 (checked under
 *  sched_state_lock).  At that point its finish-switch has run on the
 *  CPU that switched away from it: CR3 no longer points at its address
 *  space and its kernel stack is no longer in use.
 */

static spinlock_t sched_state_lock;
static sched_task_t *all_tasks;
static sched_task_t *sleep_head;
/*
 * Timed waiters (futex waits with a deadline).  Separate from the sleep
 * list because their wake is a -ETIMEDOUT on a wait queue, not a plain
 * READY transition, and they must be unlinked from that wait queue at the
 * same time.  A task is on at most one of the two lists; both share the
 * @wake_tick deadline field and are protected by sched_state_lock.
 */
static sched_task_t *timeout_head;
/*
 * Two views of the same tick stream.  @system_ticks is the low 32 bits
 * used by the deadline arithmetic (wake_tick is compared as a signed
 * 32-bit difference, so it wraps correctly).  @monotonic_ticks never
 * wraps and is what sched_get_ticks() reports to timekeeping.
 */
static volatile uint32_t system_ticks;
static volatile uint64_t monotonic_ticks;
static uint32_t next_pid = SCHED_FIRST_DYNAMIC_PID;
static uint32_t next_cpu_rr;

/* Assembly function defined in switch.asm / switch.S. */
extern void switch_to_task(uintptr_t *old_esp, uintptr_t new_esp);

/* ------------------------------------------------------------------ */
/* Run queues                                                          */
/* ------------------------------------------------------------------ */

/* Caller holds c->queue_lock. */
static sched_task_t *rq_pop(struct cpu *c)
{
    sched_task_t *t = c->run_head;

    if (!t)
        return NULL;

    c->run_head = t->next;
    if (!c->run_head)
        c->run_tail = NULL;
    t->next = NULL;
    return t;
}

/*
 * Enqueue on @c.  Takes the queue lock itself (nested under
 * sched_state_lock when the caller holds it).  A task that is still on a
 * CPU must never be queued.
 */
static void enqueue_on(struct cpu *c, sched_task_t *t)
{
    uint32_t flags;

    if (t->on_cpu != 0)
        return; /* the finisher will retry once on_cpu is cleared */

    spin_lock_irqsave(&c->queue_lock, &flags);
    t->next = NULL;
    if (c->run_tail)
        c->run_tail->next = t;
    else
        c->run_head = t;
    c->run_tail = t;
    spin_unlock_irqrestore(&c->queue_lock, flags);
}

/* Round-robin across online CPUs.  Caller holds sched_state_lock. */
static struct cpu *pick_cpu(void)
{
    uint32_t n = cpu_count();

    if (n == 0)
        n = 1;

    for (uint32_t i = 0; i < n; i++)
    {
        struct cpu *c = &cpus[(next_cpu_rr++) % n];
        if (c->online)
            return c;
    }

    return &cpus[0];
}

/*
 * Remove @t from whichever run queue holds it.  Caller holds
 * sched_state_lock (the documented order is sched_state_lock ->
 * queue_lock).  Used when a thread is retired while it sits READY in a
 * queue: it must not stay linked there, or the scheduler could pop it
 * after the reaper freed it.
 */
static void rq_remove_task(sched_task_t *t)
{
    const uint32_t n = cpu_count();

    for (uint32_t i = 0; i < n; i++)
    {
        struct cpu *c = &cpus[i];
        int found = 0;

        if (!c->online)
            continue;

        spin_lock(&c->queue_lock);

        sched_task_t **pp = &c->run_head;
        sched_task_t *prev = NULL;
        while (*pp && *pp != t)
        {
            prev = *pp;
            pp = &(*pp)->next;
        }
        if (*pp)
        {
            *pp = t->next;
            if (c->run_tail == t)
                c->run_tail = prev;
            t->next = NULL;
            found = 1;
        }

        spin_unlock(&c->queue_lock);

        if (found)
            return;
    }
}

/*
 * Pop from this CPU's queue, then steal from another CPU's queue when it
 * is empty.  Called with interrupts disabled; at most one queue lock is
 * held at any time, so stealing cannot deadlock.
 */
static sched_task_t *take_next(struct cpu *self)
{
    sched_task_t *t;

    spin_lock(&self->queue_lock);
    t = rq_pop(self);
    spin_unlock(&self->queue_lock);
    if (t)
        return t;

    const uint32_t n = cpu_count();
    for (uint32_t i = 1; i < n; i++)
    {
        struct cpu *v = &cpus[(self->index + i) % n];
        if (!v->online)
            continue;

        spin_lock(&v->queue_lock);
        t = rq_pop(v);
        spin_unlock(&v->queue_lock);
        if (t)
            return t;
    }

    return NULL;
}

/* ------------------------------------------------------------------ */
/* Wait queues                                                         */
/* ------------------------------------------------------------------ */

/*
 * The wait-queue list is protected by sched_state_lock (see sched.h).
 * These helpers assume the caller holds it; the public wrappers take it.
 */
static void wq_append(wait_queue_t *wq, sched_task_t *t)
{
    t->wait_next = NULL;
    t->wait_queue = wq;
    if (wq->tail)
        wq->tail->wait_next = t;
    else
        wq->head = t;
    wq->tail = t;
}

/*
 * Unlink @t from the timeout list.  Caller holds sched_state_lock.  Safe on
 * a task that is not armed; clearing @timeout_armed first makes the tick
 * and a normal waker mutually exclusive (both run under the same lock).
 */
static void timeout_disarm(sched_task_t *t)
{
    sched_task_t **pp;

    if (!t->timeout_armed)
        return;

    pp = &timeout_head;
    while (*pp && *pp != t)
        pp = &(*pp)->timeout_next;

    if (*pp)
        *pp = t->timeout_next;
    t->timeout_next = NULL;
    t->timeout_armed = 0;
}

/* Caller holds sched_state_lock. */
static void wq_remove(wait_queue_t *wq, sched_task_t *t)
{
    sched_task_t **pp = &wq->head;
    sched_task_t *prev = NULL;

    while (*pp && *pp != t)
    {
        prev = *pp;
        pp = &(*pp)->wait_next;
    }
    if (!*pp)
        return;

    *pp = t->wait_next;
    if (wq->tail == t)
        wq->tail = prev;
    t->wait_next = NULL;
    t->wait_queue = NULL;

    /* A task that leaves a wait queue can no longer time out on it. */
    timeout_disarm(t);
}

void sched_block_prepare(wait_queue_t *wq)
{
    sched_task_t *cur = this_cpu()->current;
    uint32_t flags;

    if (!cur || !wq)
        return;

    spin_lock_irqsave(&sched_state_lock, &flags);
    cur->ipc_status = 0;
    cur->state = TASK_BLOCKED;
    wq_append(wq, cur);
    spin_unlock_irqrestore(&sched_state_lock, flags);
}

int sched_block_finish(void)
{
    sched_task_t *cur = this_cpu()->current;

    /*
     * The caller has already released its condition lock.  A waker may
     * have run in between and set ipc_status / moved us back to READY;
     * sched_schedule() handles that (it only marks a RUNNING task READY).
     */
    sched_schedule();
    return cur ? (int)cur->ipc_status : -1;
}

int sched_block_on(wait_queue_t *wq)
{
    sched_block_prepare(wq);
    return sched_block_finish();
}

void sched_block_timeout(wait_queue_t *wq, uint32_t ticks)
{
    sched_task_t *cur = this_cpu()->current;
    uint32_t flags;

    if (!cur || !wq)
        return;

    spin_lock_irqsave(&sched_state_lock, &flags);

    cur->ipc_status = 0;
    cur->state = TASK_BLOCKED;
    wq_append(wq, cur);

    cur->wake_tick = (uint32_t)sched_get_ticks() + ticks;
    cur->timeout_next = timeout_head;
    timeout_head = cur;
    cur->timeout_armed = 1;

    spin_unlock_irqrestore(&sched_state_lock, flags);
}

int sched_ipc_block_prepare(wait_queue_t *wq, struct ipc_wait *wait,
                            int has_timeout, uint32_t ticks)
{
    sched_task_t *cur = this_cpu()->current;
    uint32_t flags;

    if (!cur || !wq || !wait)
        return -EINVAL;

    spin_lock_irqsave(&sched_state_lock, &flags);
    if (cur->exit_requested)
    {
        cur->ipc_wait_active = NULL;
        cur->ipc_cancel_pending = 0;
        spin_unlock_irqrestore(&sched_state_lock, flags);
        return -EINTR;
    }
    if (cur->ipc_cancel_pending)
    {
        cur->ipc_wait_active = NULL;
        cur->ipc_cancel_pending = 0;
        spin_unlock_irqrestore(&sched_state_lock, flags);
        return -ECANCELED;
    }

    cur->ipc_wait_active = wait;
    cur->ipc_status = 0;
    cur->state = TASK_BLOCKED;
    wq_append(wq, cur);

    if (has_timeout)
    {
        cur->wake_tick =
            __atomic_load_n(&system_ticks, __ATOMIC_RELAXED) + ticks;
        cur->timeout_next = timeout_head;
        timeout_head = cur;
        cur->timeout_armed = 1;
    }

    spin_unlock_irqrestore(&sched_state_lock, flags);
    return 0;
}

void sched_ipc_block_clear(void)
{
    sched_task_t *cur = this_cpu()->current;
    uint32_t flags;

    if (!cur)
        return;

    spin_lock_irqsave(&sched_state_lock, &flags);
    cur->ipc_wait_active = NULL;
    cur->ipc_cancel_pending = 0;
    spin_unlock_irqrestore(&sched_state_lock, flags);
}

int sched_ipc_cancel(uint32_t target_tid)
{
    sched_task_t *self = this_cpu()->current;
    sched_task_t *target = NULL;
    cred_t *self_cred;
    uint32_t flags;
    int rc = 0;

    if (!self || !self->proc)
        return -ESRCH;
    if (target_tid == 0)
        return -EINVAL;

    /* Snapshot before taking the scheduler lock (cred_lock nests inside). */
    self_cred = cred_current_get();
    if (!self_cred)
        return -ESRCH;

    spin_lock_irqsave(&sched_state_lock, &flags);

    for (sched_task_t *t = all_tasks; t; t = t->all_next)
    {
        if (t->pid == target_tid)
        {
            target = t;
            break;
        }
    }

    if (!target || target->state == TASK_ZOMBIE)
    {
        rc = -ESRCH;
        goto out;
    }

    if (!target->proc || target->proc->page_dir == 0)
    {
        rc = -EPERM;
        goto out;
    }

    /*
     * Cancelling another process's wait is an IPC-owner operation:
     * CAP_IPC_OWNER bypasses, otherwise only the same process or the same
     * effective identity may do it (Auth-A A7-05).
     */
    if (self->proc != target->proc &&
        !cred_has_cap(self_cred, CAP_IPC_OWNER))
    {
        cred_t *target_cred = cred_proc_get(target->proc);
        const int same_id = target_cred &&
                            (self_cred->euid == target_cred->euid ||
                             self_cred->euid == target_cred->uid ||
                             self_cred->euid == target_cred->suid);

        cred_put(target_cred);
        if (!same_id)
        {
            rc = -EPERM;
            goto out;
        }
    }

    if (target->ipc_wait_active != NULL)
    {
        if (target->state == TASK_BLOCKED && target->wait_queue != NULL)
        {
            wq_remove(target->wait_queue, target);
            target->ipc_status = (uint32_t)(-ECANCELED);
            target->state = TASK_READY;
            if (target->on_cpu == 0)
                enqueue_on(pick_cpu(), target);
        }
        else
        {
            target->ipc_cancel_pending = 1;
        }
    }

out:
    spin_unlock_irqrestore(&sched_state_lock, flags);
    cred_put(self_cred);
    if (rc == -EPERM)
        klog_audit(LOG_EVENT_AUTH_DENIED, rc, "sched",
                   "ipc cancel denied tid=%u", target_tid);
    return rc;
}

sched_task_t *sched_wq_pop(wait_queue_t *wq)
{
    sched_task_t *t;
    uint32_t flags;

    spin_lock_irqsave(&sched_state_lock, &flags);
    t = wq->head;
    if (t)
        wq_remove(wq, t);
    spin_unlock_irqrestore(&sched_state_lock, flags);
    return t;
}

int sched_wq_requeue(wait_queue_t *from, wait_queue_t *to, uintptr_t key,
                     uintptr_t new_key, int max)
{
    int moved = 0;
    uint32_t flags;

    if (!from || !to || max <= 0)
        return 0;

    spin_lock_irqsave(&sched_state_lock, &flags);

    /*
     * Same queue (two words in one hash bucket): nothing to move, but the
     * waiters must still be re-keyed or a later wake on @new_key would not
     * find them.  Keep their FIFO positions.
     */
    if (from == to)
    {
        for (sched_task_t *t = from->head; t && moved < max; t = t->wait_next)
        {
            if (key == 0 || t->wait_key == key)
            {
                t->wait_key = new_key;
                moved++;
            }
        }
        spin_unlock_irqrestore(&sched_state_lock, flags);
        return moved;
    }

    sched_task_t *prev = NULL;
    sched_task_t *t = from->head;
    while (t && moved < max)
    {
        sched_task_t *next = t->wait_next;

        if (key == 0 || t->wait_key == key)
        {
            if (prev)
                prev->wait_next = next;
            else
                from->head = next;
            if (from->tail == t)
                from->tail = prev;

            t->wait_next = NULL;
            t->wait_queue = to;
            t->wait_key = new_key;
            if (to->tail)
                to->tail->wait_next = t;
            else
                to->head = t;
            to->tail = t;
            moved++;
        }
        else
        {
            prev = t;
        }
        t = next;
    }

    spin_unlock_irqrestore(&sched_state_lock, flags);
    return moved;
}

int sched_wq_wake_matching(wait_queue_t *wq, uintptr_t key, uint32_t bitset,
                          int max, int status)
{
    int woken = 0;
    uint32_t flags;

    if (!wq || max <= 0)
        return 0;

    spin_lock_irqsave(&sched_state_lock, &flags);

    sched_task_t *t = wq->head;
    while (t && woken < max)
    {
        sched_task_t *next = t->wait_next;

        if ((key == 0 || t->wait_key == key) && (t->wait_bitset & bitset))
        {
            wq_remove(wq, t);
            t->ipc_status = (uint32_t)status;
            if (t->state == TASK_BLOCKED)
                t->state = TASK_READY;
            /* Still on a CPU: its finisher queues it after the switch. */
            if (t->state == TASK_READY && t->on_cpu == 0)
                enqueue_on(pick_cpu(), t);
            woken++;
        }
        t = next;
    }

    spin_unlock_irqrestore(&sched_state_lock, flags);
    return woken;
}

void sched_wq_append(wait_queue_t *wq, sched_task_t *t)
{
    uint32_t flags;

    if (!wq || !t)
        return;

    spin_lock_irqsave(&sched_state_lock, &flags);
    wq_append(wq, t);
    spin_unlock_irqrestore(&sched_state_lock, flags);
}

int sched_wq_remove_wake(wait_queue_t *wq, sched_task_t *t, int status)
{
    uint32_t flags;

    if (!wq || !t)
        return -1;

    spin_lock_irqsave(&sched_state_lock, &flags);

    if (t->wait_queue != wq)
    {
        spin_unlock_irqrestore(&sched_state_lock, flags);
        return -1;
    }

    wq_remove(wq, t);
    t->ipc_status = (uint32_t)status;
    if (t->state == TASK_BLOCKED)
        t->state = TASK_READY;
    if (t->state == TASK_READY && t->on_cpu == 0)
        enqueue_on(pick_cpu(), t);

    spin_unlock_irqrestore(&sched_state_lock, flags);
    return 0;
}

int sched_wq_reply_wake(wait_queue_t *wq, sched_task_t *target,
                        uint32_t target_tid, const uintptr_t words[4],
                        int status)
{
    uint32_t flags;

    if (!wq || !target)
        return -1;

    spin_lock_irqsave(&sched_state_lock, &flags);

    /*
     * Walk the live queue rather than dereferencing @target directly: if
     * the caller died and was reaped before reply(), it was unlinked from
     * @wq prior to freeing, so it will not be found here.
     */
    sched_task_t *found = NULL;
    for (sched_task_t *it = wq->head; it; it = it->wait_next)
    {
        if (it == target && it->pid == target_tid)
        {
            found = it;
            break;
        }
    }

    if (!found)
    {
        spin_unlock_irqrestore(&sched_state_lock, flags);
        return -1;
    }

    if (words)
    {
        found->ipc_msg[0] = words[0];
        found->ipc_msg[1] = words[1];
        found->ipc_msg[2] = words[2];
        found->ipc_msg[3] = words[3];
    }

    wq_remove(wq, found);
    found->ipc_status = (uint32_t)status;
    if (found->state == TASK_BLOCKED)
        found->state = TASK_READY;
    if (found->state == TASK_READY && found->on_cpu == 0)
        enqueue_on(pick_cpu(), found);

    spin_unlock_irqrestore(&sched_state_lock, flags);
    return 0;
}

int sched_wq_abort(sched_task_t *t, int status)
{
    uint32_t flags;

    if (!t)
        return -1;

    spin_lock_irqsave(&sched_state_lock, &flags);

    const int queued = t->wait_queue != NULL;
    if (queued)
        wq_remove(t->wait_queue, t);

    t->ipc_status = (uint32_t)status;
    if (t->state == TASK_BLOCKED)
        t->state = TASK_READY;
    if (t->state == TASK_READY && t->on_cpu == 0)
        enqueue_on(pick_cpu(), t);

    spin_unlock_irqrestore(&sched_state_lock, flags);
    return queued ? 0 : -1;
}

void sched_wake(sched_task_t *t, int status)
{
    uint32_t flags;

    if (!t)
        return;

    spin_lock_irqsave(&sched_state_lock, &flags);

    t->ipc_status = (uint32_t)status;

    if (t->state == TASK_BLOCKED)
        t->state = TASK_READY;

    /*
     * A task still on a CPU is enqueued by sched_finish_switch() once it
     * has actually switched away; enqueueing it now would let another CPU
     * run it twice.
     */
    if (t->state == TASK_READY && t->on_cpu == 0)
        enqueue_on(pick_cpu(), t);

    spin_unlock_irqrestore(&sched_state_lock, flags);
}

/* ------------------------------------------------------------------ */
/* Init                                                                */
/* ------------------------------------------------------------------ */

static sched_task_t *make_idle(struct cpu *c, uintptr_t stack_top)
{
    sched_task_t *idle = (sched_task_t *)kmalloc_fatal(
        sizeof(sched_task_t), "idle task descriptor");

    memset(idle, 0, sizeof(*idle));
    idle->pid = SCHED_IDLE_PID;
    /*
     * Every thread belongs to a process, kernel-only ones included: the
     * idle task's process has no address space (page_dir 0 = kernel
     * directory), no handle table, the boot credential and cwd "/".
     */
    idle->proc = process_create(idle->pid);
    if (!idle->proc)
        panic("SCHED: Failed to allocate idle process");
    /* "idle0", "idle1", ...: one per CPU for kernel diagnostics. */
    {
        char *comm = idle->proc->comm;
        uint32_t index = c->index;
        char digits[10];
        int n = 0;

        while (index > 0)
        {
            digits[n++] = (char)('0' + index % 10);
            index /= 10;
        }
        comm[0] = 'i';
        comm[1] = 'd';
        comm[2] = 'l';
        comm[3] = 'e';
        if (n == 0)
            digits[n++] = '0';
        for (int i = 0; i < n && 4 + i < PROCESS_COMM_LEN - 1; i++)
            comm[4 + i] = digits[n - 1 - i];
        comm[4 + n] = '\0';
    }
    idle->state = TASK_RUNNING;
    idle->priority = 1;
    idle->time_slice = 10;
    idle->kernel_stack_top = stack_top;
    idle->on_cpu = c->index + 1;

    /* Idle contexts are permanent and CPU-local. They never enter the
     * global task list used by ps, kill, wait and PID allocation. */
    c->idle = idle;
    c->current = idle;
    c->prev_task = NULL;
    c->run_head = NULL;
    c->run_tail = NULL;
    c->need_resched = 0;

    return idle;
}

void sched_init(void)
{
    struct cpu *c = this_cpu();

    /* The boot flow becomes CPU 0's idle task. */
    make_idle(c, c->kernel_stack_top);

    console_puts("[OK] sched init"); console_putc('\n');
}

void sched_cpu_prepare(struct cpu *c)
{
    make_idle(c, c->kernel_stack_top);
}

/* ------------------------------------------------------------------ */
/* Switching                                                           */
/* ------------------------------------------------------------------ */

void sched_finish_switch(void)
{
    struct cpu *c = this_cpu();
    sched_task_t *done = c->prev_task;

    if (!done)
        return;

    c->prev_task = NULL;

    uint32_t flags;
    spin_lock_irqsave(&sched_state_lock, &flags);

    done->on_cpu = 0;

    /* A task that was preempted (or a woken sleeper) goes back on a
     * queue only now, never while it was still running.  The idle task is
     * never queued. */
    if (done->state == TASK_READY && done != c->idle)
    {
        enqueue_on(pick_cpu(), done);
    }
    else if (done->state == TASK_ZOMBIE && done->proc &&
             done->pid != done->proc->leader_tid)
    {
        /*
         * A dead non-leader thread: its process reference is already
         * dropped (sched_exit) and the leader zombie, not this task, is
         * what wait() reports.  The switch is complete, so its kernel
         * stack and saved frame are no longer in use on any CPU: unlink
         * and free them here.  The leader's task is kept until the whole
         * process is reaped.
         */
        sched_task_t **pp = &all_tasks;

        while (*pp && *pp != done)
            pp = &(*pp)->all_next;
        if (*pp)
        {
            *pp = done->all_next;
            cred_put(done->ipc_peer_cred);
            done->ipc_peer_cred = NULL;
            kfree((void *)(uintptr_t)done->stack_base);
            kfree(done->user_regs);
            kfree(done);
        }
    }

    spin_unlock_irqrestore(&sched_state_lock, flags);
}

void sched_schedule(void)
{
    struct cpu *c = this_cpu();
    const uint32_t flags = irq_disable_save();

    /*
     * Hold sched_state_lock across take_next() AND the state/on_cpu
     * transition so retire_other_threads() can never see a popped task
     * with on_cpu == 0, mark it zombie, and let the reaper free it while
     * this CPU switches onto it.  Lock order: sched_state_lock -> queue_lock.
     */
    spin_lock(&sched_state_lock);

    sched_task_t *prev = c->current;
    sched_task_t *next = take_next(c);

    /* A thread retired by exit_group may still sit in a run queue. */
    while (next && next->state == TASK_ZOMBIE)
        next = take_next(c);

    if (!next)
        next = c->idle;

    if (next == prev)
    {
        c->need_resched = 0;
        spin_unlock(&sched_state_lock);
        irq_restore(flags);
        return;
    }

    /*
     * The outgoing task is marked READY but NOT queued here: it is still
     * executing on this CPU until switch_to_task() has saved its stack.
     * sched_finish_switch() queues it after the switch.  The idle task is
     * never queued.
     */
    if (prev && prev->state == TASK_RUNNING)
        prev->state = TASK_READY;

    next->state = TASK_RUNNING;
    next->on_cpu = c->index + 1;
    c->prev_task = prev;
    c->current = next;
    c->need_resched = 0;

    spin_unlock(&sched_state_lock);

    if (next->kernel_stack_top)
        tss_set_stack(next->kernel_stack_top);

    /*
     * Every address space maps the kernel half, so CR3 can be switched
     * before the stack switch.  This is per CPU: paging_switch() updates
     * this CPU's page_dir field and CR3 only.  Threads of one process share
     * a page directory, so the switch is a no-op between them.
     */
    paging_switch(next->proc ? next->proc->page_dir : 0);

    /*
     * Floating-point context: save the outgoing task's live state (if it
     * used FP) and arm the lazy switch for the incoming one.  On i386
     * this sets CR0.TS so the incoming task's first FP instruction traps
     * into #NM; riscv64 does it at the trap boundary instead and this
     * hook is a no-op.
     */
    arch_fpu_switch_out(prev);

    switch_to_task(&prev->esp, next->esp);

    /*
     * Resumed here in some task's context on this CPU.  Finish the switch
     * that brought us in, then restore this context's interrupt state.
     */
    sched_finish_switch();
    irq_restore(flags);
}

void sched_ap_start(void)
{
    for (;;)
    {
        sched_schedule();

        /* Queue empty: halt with interrupts enabled; the timer
         * (and any IPI) wakes this CPU. */
        arch_idle_wait();
    }
}

/* ------------------------------------------------------------------ */
/* Task management                                                     */
/* ------------------------------------------------------------------ */

void sched_add_task(sched_task_t *task)
{
    if (!task)
        return;

    uint32_t flags;
    spin_lock_irqsave(&sched_state_lock, &flags);

    task->state = TASK_READY;
    task->on_cpu = 0;
    task->all_next = all_tasks;
    all_tasks = task;

    enqueue_on(pick_cpu(), task);

    spin_unlock_irqrestore(&sched_state_lock, flags);
}

/**
 * sched_tick - Periodic timer interrupt handler (one per CPU)
 *
 * Runs from each CPU's LAPIC timer.  Wakes sleepers whose deadline has
 * passed (any CPU may do that), charges the running task a tick and
 * preempts it when its slice expires.
 */
void sched_tick(int from_user)
{
    struct cpu *c = this_cpu();

    /*
     * Only CPU 0 advances global wall/monotonic time and wakes timed
     * sleepers/waiters: otherwise N CPUs would advance the clock at N * 100 Hz.
     */
    if (c->index == 0)
    {
        const uint32_t now =
            __atomic_add_fetch(&system_ticks, 1, __ATOMIC_RELAXED);
        const uint64_t mono =
            __atomic_add_fetch(&monotonic_ticks, 1, __ATOMIC_RELAXED);
        time_tick_advance(mono);

        uint32_t flags;
        spin_lock_irqsave(&sched_state_lock, &flags);

        sched_task_t **pp = &sleep_head;
        while (*pp)
        {
            sched_task_t *t = *pp;

            if ((int32_t)(now - t->wake_tick) >= 0)
            {
                *pp = t->sleep_next;
                t->sleep_next = NULL;
                if (t->state == TASK_BLOCKED)
                {
                    t->state = TASK_READY;
                    /* Still on a CPU: its finisher will queue it. */
                    if (t->on_cpu == 0)
                        enqueue_on(pick_cpu(), t);
                }
            }
            else
            {
                pp = &t->sleep_next;
            }
        }

        sched_task_t **tp = &timeout_head;
        while (*tp)
        {
            sched_task_t *t = *tp;

            if ((int32_t)(now - t->wake_tick) >= 0)
            {
                *tp = t->timeout_next;
                t->timeout_next = NULL;
                t->timeout_armed = 0;

                if (t->wait_queue && t->state == TASK_BLOCKED)
                {
                    wq_remove(t->wait_queue, t);
                    t->ipc_status = (uint32_t)(-ETIMEDOUT);
                    t->state = TASK_READY;
                    if (t->on_cpu == 0)
                        enqueue_on(pick_cpu(), t);
                }
            }
            else
            {
                tp = &t->timeout_next;
            }
        }

        spin_unlock_irqrestore(&sched_state_lock, flags);
    }

    sched_task_t *cur = c->current;
    if (!cur)
        return;

    /*
     * Only terminate immediately on a timer tick that interrupted USER
     * mode!  If the thread was interrupted in kernel mode (inside an
     * interrupt-enabled syscall), it may hold locks; let it unwind and exit
     * at the syscall return boundary instead.
     */
    if (cur->exit_requested && cur != c->idle)
    {
        if (from_user)
            sched_exit(cur->proc->exit_status);
        c->need_resched = 1;
    }

    /*
     * Idle is never preempted, but it must still pick up work another CPU
     * queued (or that the boot flow enqueued): schedule, which returns
     * immediately when the queue is empty.
     */
    if (cur == c->idle)
    {
        sched_schedule();
        return;
    }

    if (cur->time_slice > 0)
        cur->time_slice--;

    if (cur->time_slice == 0)
    {
        cur->time_slice = 10;
        c->need_resched = 1;
    }

    /* A tick can interrupt a plain spin_lock critical section. Finish
     * the syscall before switching away from a non-idle kernel context. */
    if (from_user && c->need_resched)
        sched_schedule();
}

int sched_wait_child_opts(int target_pid, int *status, int options)
{
    struct cpu *c = this_cpu();
    sched_task_t *cur = c->current;
    process_t *cur_proc = cur ? cur->proc : NULL;

    if (!cur_proc)
        return -ESRCH;
    if (target_pid < -1 ||
        (options & ~(WAIT_WNOHANG | WAIT_WUNTRACED | WAIT_WCONTINUED)) != 0)
        return -EINVAL;

    int has_child = 0;

    for (;;)
    {
        process_t *victim = NULL;
        sched_task_t *t;
        uint32_t flags;

        spin_lock_irqsave(&sched_state_lock, &flags);

        has_child = 0;

        /*
         * wait() is process-oriented: only the thread-group leader's task
         * represents a child, and it is reportable once the whole process
         * has exited.  Threads of the caller's own process are not
         * children (a thread exit is joined, not waited for).
         */
        for (t = all_tasks; t; t = t->all_next)
        {
            process_t *p = t->proc;

            if (!p || p == cur_proc || p->parent_pid != cur_proc->pid)
                continue;
            if (t->pid != p->leader_tid)
                continue;
            if (target_pid > 0 && p->pid != (uint32_t)target_pid)
                continue;

            has_child = 1;

            if (!p->has_exited)
            {
                /*
                 * Stop/continue observations are one-shot: consume the
                 * event under the lock and report the encoded status.
                 * Exit always wins (checked above on the next round).
                 */
                if ((options & WAIT_WUNTRACED) && p->group_stop_event)
                {
                    const int st =
                        signal_wait_status_stopped(p->group_stop_sig);

                    p->group_stop_event = 0;
                    if (status)
                        *status = st;
                    spin_unlock_irqrestore(&sched_state_lock, flags);
                    return (int)p->pid;
                }
                if ((options & WAIT_WCONTINUED) && p->group_cont_event)
                {
                    p->group_cont_event = 0;
                    if (status)
                        *status = signal_wait_status_continued();
                    spin_unlock_irqrestore(&sched_state_lock, flags);
                    return (int)p->pid;
                }
                continue;
            }

            /*
             * Never destroy an address space or handle table while a
             * thread still runs on a CPU: on_cpu is cleared only after
             * its CR3 switch is complete.  (A forced-retired thread may
             * have been detached before it switched out.)
             */
            int busy = 0;
            for (sched_task_t *u = all_tasks; u; u = u->all_next)
            {
                if (u->proc == p && u->on_cpu != 0)
                {
                    busy = 1;
                    break;
                }
            }
            if (busy)
                continue;

            victim = p;
            break;
        }

        if (victim)
        {
            const int pid = (int)victim->pid;

            if (status)
                *status = victim->exit_status;

            /*
             * Free every task of the dead process (the leader included),
             * then release the process itself outside the lock.  Removing
             * the leader from all_tasks first is what makes a concurrent
             * waiter in another thread miss it.
             */
            sched_task_t **pp = &all_tasks;
            while (*pp)
            {
                sched_task_t *t2 = *pp;

                if (t2->proc == victim)
                {
                    *pp = t2->all_next;
                    cred_put(t2->ipc_peer_cred);
                    t2->ipc_peer_cred = NULL;
                    kfree((void *)(uintptr_t)t2->stack_base);
                    kfree(t2->user_regs);
                    kfree(t2);
                }
                else
                {
                    pp = &t2->all_next;
                }
            }

            spin_unlock_irqrestore(&sched_state_lock, flags);

            /*
             * Drops the identity reference.  The last thread already
             * dropped its own, so this frees the address space, handle
             * table and VMA list -- after every thread switched away.
             */
            process_dereference(victim);
            return pid;
        }

        spin_unlock_irqrestore(&sched_state_lock, flags);

        if (!has_child)
            return -ECHILD;

        if (options & WAIT_WNOHANG)
            return 0;

        if (cur->exit_requested)
            return -EINTR;

        sched_schedule();
    }
}

int sched_wait_child(int *status)
{
    const int rc = sched_wait_child_opts(-1, status, 0);
    return rc < 0 ? -1 : rc;
}

/* ------------------------------------------------------------------ */
/* Process signaling and introspection                                 */
/* ------------------------------------------------------------------ */

/*
 * Unlink @t from the sleep list.  Caller holds sched_state_lock.  A task
 * woken for exit must leave the list: the tick would otherwise wake it a
 * second time and enqueue it twice.
 */
static void sleep_remove(sched_task_t *t)
{
    sched_task_t **pp = &sleep_head;

    while (*pp && *pp != t)
        pp = &(*pp)->sleep_next;
    if (*pp)
    {
        *pp = t->sleep_next;
        t->sleep_next = NULL;
    }
}

/*
 * Ask @t to die.  Caller holds sched_state_lock.
 *
 * The exit itself is cooperative: the thread runs sched_exit() at its next
 * safe point (timer tick or syscall return), never in the middle of a
 * locked kernel section.  A blocked or stopped thread must therefore be
 * made runnable; a running one is already on a CPU and only needs the
 * flag (a READY one is already queued).
 */
static void wake_for_exit(sched_task_t *t)
{
    t->exit_requested = 1;

    if (t->state == TASK_READY || t->state == TASK_RUNNING)
        return;
    if (t->state != TASK_BLOCKED && t->state != TASK_STOPPED)
        return;

    if (t->wait_queue)
        wq_remove(t->wait_queue, t);
    else
        sleep_remove(t);
    timeout_disarm(t);

    /* Ensure blocked IPC/futex waiters see an error instead of 0 (success). */
    t->ipc_status = (uint32_t)(-EINTR);
    t->state = TASK_READY;
    if (t->on_cpu == 0)
        enqueue_on(pick_cpu(), t);
}

/* Find a live process by thread-group id.  Caller holds sched_state_lock. */
static process_t *process_find_locked(uint32_t pid)
{
    for (sched_task_t *t = all_tasks; t; t = t->all_next)
    {
        if (t->proc && t->proc->pid == pid)
            return t->proc;
    }
    return NULL;
}

/*
 * SIGCHLD to the parent of @p when the child exits, stops or continues.
 * Only a handler makes it visible: SIG_DFL for SIGCHLD is ignore and
 * SIG_IGN discards it.  Caller holds sched_state_lock.
 */
static void notify_parent_locked(process_t *p, int sig)
{
    process_t *parent;

    if (!p || p->parent_pid == 0 || p->parent_pid == p->pid)
        return;
    parent = process_find_locked((uint32_t)p->parent_pid);
    if (!parent)
        return;
    if (parent->sig_actions[sig].handler == SIG_DFL ||
        parent->sig_actions[sig].handler == SIG_IGN)
        return;
    parent->sig_pending |= signal_mask(sig);
}

/*
 * Apply a terminate default action (or SIGKILL) to @p.  The whole thread
 * group dies with 128+sig: the legacy MUPIX waitable status whose low
 * seven bits are the signal.  group_exit keeps it through sched_exit().
 * Caller holds sched_state_lock.
 */
static void terminate_process_locked(process_t *p, int sig)
{
    p->group_exit = 1;
    p->exit_status = 128 + sig;

    /* A killed stopped process reports its death, not the old stop. */
    p->group_stop_sig = 0;
    p->group_stop_event = 0;
    p->group_cont_event = 0;

    for (sched_task_t *t = all_tasks; t; t = t->all_next)
    {
        if (t->proc != p || t->state == TASK_ZOMBIE)
            continue;
        wake_for_exit(t);
    }
}

/*
 * Stop every thread of @p (SIGSTOP/SIGTSTP/SIGTTIN/SIGTTOU).  The first
 * stop signal is kept in group_stop_sig until SIGCONT.  A blocked thread
 * is unlinked and unwinds with -EINTR once continued; a READY one leaves
 * the run queue; a RUNNING one leaves the CPU at its next schedule point.
 * Caller holds sched_state_lock.
 */
static void group_stop_locked(process_t *p, int sig)
{
    if (signal_group_stop_begin(&p->group_stop_sig, sig))
        p->group_stop_event = 1;

    for (sched_task_t *t = all_tasks; t; t = t->all_next)
    {
        if (t->proc != p || t->state == TASK_ZOMBIE ||
            t->state == TASK_STOPPED)
            continue;

        if (t->state == TASK_BLOCKED)
        {
            if (t->wait_queue)
                wq_remove(t->wait_queue, t);
            else
                sleep_remove(t);
            timeout_disarm(t);
            t->ipc_status = (uint32_t)(-EINTR);
        }
        else if (t->state == TASK_READY)
        {
            rq_remove_task(t);
        }

        t->state = TASK_STOPPED;
    }

    notify_parent_locked(p, SIGCHLD);
}

/*
 * SIGCONT: clear the stop state and make every stopped thread runnable
 * again.  Pending stop signals are discarded (POSIX).  Caller holds
 * sched_state_lock.
 */
static void group_continue_locked(process_t *p)
{
    if (signal_group_stop_end(&p->group_stop_sig) == 0)
        return; /* was not stopped: no continue event */

    /* The stop report is superseded by the continue report. */
    p->group_stop_event = 0;
    p->group_cont_event = 1;

    p->sig_pending &= ~(signal_mask(SIGTSTP) | signal_mask(SIGSTOP) |
                        signal_mask(SIGTTIN) | signal_mask(SIGTTOU));

    for (sched_task_t *t = all_tasks; t; t = t->all_next)
    {
        if (t->proc != p || t->state != TASK_STOPPED)
            continue;

        t->state = TASK_READY;
        if (t->on_cpu == 0)
            enqueue_on(pick_cpu(), t);
    }

    notify_parent_locked(p, SIGCHLD);
}

/*
 * Deliver one signal to @p according to its disposition.  Caller holds
 * sched_state_lock.  A process-directed signal counts as deliverable when
 * at least one live thread does not block it; otherwise it stays pending.
 */
static void signal_send_locked(process_t *p, int sig)
{
    struct k_sigaction *act = &p->sig_actions[sig];
    int deliverable = 0;
    int action;

    for (sched_task_t *t = all_tasks; t; t = t->all_next)
    {
        if (t->proc == p && t->state != TASK_ZOMBIE &&
            !signal_blocked(t->sig_blocked, sig))
        {
            deliverable = 1;
            break;
        }
    }

    /* The two uncatchable signals bypass the mask and the disposition. */
    if (sig == SIGKILL)
    {
        terminate_process_locked(p, sig);
        return;
    }
    if (sig == SIGSTOP)
    {
        group_stop_locked(p, sig);
        return;
    }
    if (sig == SIGCONT)
    {
        group_continue_locked(p);
        if (act->handler != SIG_DFL && act->handler != SIG_IGN)
            p->sig_pending |= signal_mask(sig);
        return;
    }

    if (!deliverable)
    {
        p->sig_pending |= signal_mask(sig);
        return;
    }

    if (act->handler == SIG_IGN)
        return; /* discarded */

    action = act->handler == SIG_DFL ? signal_default_action(sig)
                                     : SIG_ACT_HANDLER;

    switch (action)
    {
    case SIG_ACT_TERMINATE:
        terminate_process_locked(p, sig);
        break;
    case SIG_ACT_STOP:
        group_stop_locked(p, sig);
        break;
    case SIG_ACT_CONTINUE:
        group_continue_locked(p);
        break;
    case SIG_ACT_HANDLER:
        /*
         * S1 has no user frame yet: the signal stays pending and S2's
         * return-to-user path will deliver it.
         */
        p->sig_pending |= signal_mask(sig);
        break;
    case SIG_ACT_IGNORE:
    default:
        break;
    }
}

/*
 * POSIX kill permission (Auth-A A7-06/A7-07): CAP_KILL, or the sender's
 * real/effective uid matches the target's real or saved set-user-ID.
 * Caller holds sched_state_lock and @target is alive.
 */
static int sched_kill_allowed_locked(const cred_t *self, process_t *target)
{
    cred_t *t = cred_proc_get(target);
    int allowed;

    if (!t)
        return 0;

    allowed = cred_has_cap(self, CAP_KILL) ||
              self->euid == t->uid || self->euid == t->suid ||
              self->uid == t->uid || self->uid == t->suid;
    cred_put(t);
    return allowed;
}

int sched_kill_process(int pid, int sig)
{
    struct cpu *c = this_cpu();
    sched_task_t *self = c->current;
    cred_t *self_cred;
    uint32_t flags;
    int rc = 0;
    int resched_self = 0;

    if (!self || !self->proc)
        return -ESRCH;
    if (sig < 0 || sig > _NSIG - 1)
        return -EINVAL;
    if (pid == 0)
        return -ESRCH; /* process-group form: 04 owns the session calls */

    /* Snapshot before the scheduler lock (cred_lock nests inside it). */
    self_cred = cred_current_get();
    if (!self_cred)
        return -ESRCH;

    spin_lock_irqsave(&sched_state_lock, &flags);

    if (pid > 0)
    {
        process_t *target = NULL;

        /*
         * @pid names a process (its thread-group id) or any of its
         * threads; either way the whole process is the target, like
         * Linux kill().
         */
        for (sched_task_t *t = all_tasks; t; t = t->all_next)
        {
            process_t *p = t->proc;

            if (!p)
                continue;
            if (p->pid == (uint32_t)pid || t->pid == (uint32_t)pid)
            {
                target = p;
                break;
            }
        }

        if (!target)
        {
            rc = -ESRCH;
            goto out;
        }
        if (target->pid == SCHED_INIT_PID || target->page_dir == 0)
        {
            rc = -EPERM;
            goto out;
        }
        if (!sched_kill_allowed_locked(self_cred, target))
        {
            rc = -EPERM;
            goto out;
        }

        /* Existence/permission check only, or nothing left to change. */
        if (sig == 0 || target->has_exited)
            goto out;

        signal_send_locked(target, sig);
        if (self->state == TASK_STOPPED)
            resched_self = 1;
        goto out;
    }

    /*
     * pid == -1: every process; pid < -1: the process group -pid.
     * Only one thread per process is inspected (its leader) and targets
     * the caller cannot signal are silently skipped, like POSIX.
     */
    {
        int matched = 0;
        int sent = 0;

        for (sched_task_t *t = all_tasks; t; t = t->all_next)
        {
            process_t *p = t->proc;

            if (!p || t->pid != p->leader_tid)
                continue;
            if (pid < -1 && p->pgid != (int32_t)(-(int64_t)pid))
                continue;

            matched++;

            if (p->pid == SCHED_INIT_PID || p->page_dir == 0)
                continue;
            if (!sched_kill_allowed_locked(self_cred, p))
                continue;

            sent++;
            if (sig == 0 || p->has_exited)
                continue;

            signal_send_locked(p, sig);
        }

        if (sent == 0)
            rc = matched ? -EPERM : -ESRCH;
        if (self->state == TASK_STOPPED)
            resched_self = 1;
    }

out:
    spin_unlock_irqrestore(&sched_state_lock, flags);
    cred_put(self_cred);
    if (rc == -EPERM)
        klog_audit(LOG_EVENT_AUTH_DENIED, rc, "sched",
                   "kill denied pid=%d sig=%d", pid, sig);

    /*
     * A stop signal aimed at our own group leaves this thread marked
     * STOPPED while it still runs the kill syscall: switch away now and
     * resume here after SIGCONT.
     */
    if (resched_self)
        sched_schedule();

    return rc;
}

/* Is any live process in group @pgid?  Caller holds sched_state_lock. */
static int process_group_exists_locked(int pgid)
{
    for (sched_task_t *t = all_tasks; t; t = t->all_next)
    {
        if (t->proc && t->proc->pgid == pgid)
            return 1;
    }
    return 0;
}

/*
 * setpgid(pid, pgid) (S3).  Sessions are 04, so "the destination group is
 * in the caller's session" reduces to "the group exists"; a brand-new
 * group is created by naming the target's own pid.  The whole change is
 * one process-wide field, taken under sched_state_lock like kill.
 */
int sched_setpgid(int pid, int pgid)
{
    sched_task_t *self = this_cpu()->current;
    process_t *target;
    uint32_t flags;
    int rc = 0;

    if (!self || !self->proc)
        return -ESRCH;
    if (pgid < 0)
        return -EINVAL;
    if (pid < 0)
        return -ESRCH;

    spin_lock_irqsave(&sched_state_lock, &flags);

    target = pid == 0 ? self->proc : process_find_locked((uint32_t)pid);
    if (!target)
    {
        rc = -ESRCH;
    }
    else if (target != self->proc && target->parent_pid != self->proc->pid)
    {
        rc = -ESRCH; /* not the caller and not one of its children */
    }
    else
    {
        const int newpgid = pgid == 0 ? (int)target->pid : pgid;

        /*
         * A target's own pid always starts a group (an existing one with
         * that id, or a fresh one).  Any other group must already exist;
         * with no sessions that is the whole "same session" rule.
         */
        if (newpgid != (int)target->pid &&
            !process_group_exists_locked(newpgid))
            rc = -EPERM;
        else
            target->pgid = newpgid;
    }

    spin_unlock_irqrestore(&sched_state_lock, flags);
    if (rc == -EPERM)
        klog_audit(LOG_EVENT_AUTH_DENIED, rc, "sched",
                   "setpgid denied pid=%d pgid=%d", pid, pgid);
    return rc;
}

/* getpgid(pid) (S3): pid 0 is the caller.  Returns the group or -ESRCH. */
int sched_getpgid(int pid)
{
    sched_task_t *self = this_cpu()->current;
    process_t *target;
    uint32_t flags;
    int rc;

    if (!self || !self->proc || pid < 0)
        return -ESRCH;

    spin_lock_irqsave(&sched_state_lock, &flags);
    target = pid == 0 ? self->proc : process_find_locked((uint32_t)pid);
    rc = target ? (int)target->pgid : -ESRCH;
    spin_unlock_irqrestore(&sched_state_lock, flags);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Delivering a pending signal on the way back to user mode (S2)       */
/* ------------------------------------------------------------------ */

/*
 * Apply a pending terminate action to the current thread group: the whole
 * group dies with the legacy 128+sig status and this thread never returns.
 * Caller does not hold sched_state_lock.
 */
static void sched_signal_die(int sig)
{
    sched_task_t *t = this_cpu()->current;
    process_t *p = t ? t->proc : NULL;
    uint32_t flags;

    if (!p)
        return;

    spin_lock_irqsave(&sched_state_lock, &flags);
    terminate_process_locked(p, sig);
    spin_unlock_irqrestore(&sched_state_lock, flags);

    sched_exit(p->exit_status);
}

/* Stop the whole group (SIGSTOP/SIGTSTP/SIGTTIN/SIGTTOU), no lock held. */
static void sched_signal_stop(int sig)
{
    sched_task_t *t = this_cpu()->current;
    uint32_t flags;

    if (!t || !t->proc)
        return;

    spin_lock_irqsave(&sched_state_lock, &flags);
    group_stop_locked(t->proc, sig);
    spin_unlock_irqrestore(&sched_state_lock, flags);
}

/* Resume the whole group after SIGCONT, no lock held. */
static void sched_signal_continue(void)
{
    sched_task_t *t = this_cpu()->current;
    uint32_t flags;

    if (!t || !t->proc)
        return;

    spin_lock_irqsave(&sched_state_lock, &flags);
    group_continue_locked(t->proc);
    spin_unlock_irqrestore(&sched_state_lock, flags);
}

/*
 * Deliver one pending signal on the way back to user mode (plan 00 §3.1
 * steps 4-5).  Called by the arch return path with the saved user frame,
 * interrupts disabled and no locks held.
 *
 * The default terminate/stop/continue/ignore actions are applied here;
 * for a caught signal the handler mask and SA_RESETHAND disposition are
 * updated under the lock and the user frame is built outside it (usercopy
 * must not run under a spinlock).  The thread resumes here after a stop.
 */
void signal_deliver(struct regs *r)
{
    sched_task_t *t = this_cpu()->current;
    process_t *p = t ? t->proc : NULL;

    if (!r || !p || t->exit_requested)
        return;

    for (;;)
    {
        uint32_t flags;
        struct k_sigaction act;
        sigset_t old_mask, new_mask, pending;
        int sig, action;

        spin_lock_irqsave(&sched_state_lock, &flags);

        pending = signal_pending_effective(p->sig_pending, t->sig_pending,
                                          t->sig_blocked);
        sig = signal_select(pending);
        if (sig == 0)
        {
            spin_unlock_irqrestore(&sched_state_lock, flags);
            return;
        }

        p->sig_pending &= ~signal_mask(sig);
        t->sig_pending &= ~signal_mask(sig);

        act = p->sig_actions[sig];
        action = (sig == SIGKILL)   ? SIG_ACT_TERMINATE
                 : (sig == SIGSTOP) ? SIG_ACT_STOP
                                    : signal_resolve_action(&act, sig);

        if (action == SIG_ACT_HANDLER)
        {
            old_mask = t->sig_blocked;
            new_mask = signal_handler_mask(old_mask, &act, sig);
            t->sig_blocked = new_mask;

            if (act.sa_flags & SA_RESETHAND)
            {
                p->sig_actions[sig].handler = SIG_DFL;
                p->sig_actions[sig].restorer = SIG_RESTORER_DFL;
                p->sig_actions[sig].sa_mask = 0;
                p->sig_actions[sig].sa_flags = 0;
            }

            spin_unlock_irqrestore(&sched_state_lock, flags);

            if (arch_signal_setup_frame(r, sig, (uintptr_t)act.handler,
                                        (uintptr_t)act.restorer,
                                        old_mask) < 0)
                sched_signal_die(SIGSEGV);
            return;
        }

        spin_unlock_irqrestore(&sched_state_lock, flags);

        switch (action)
        {
        case SIG_ACT_TERMINATE:
            sched_signal_die(sig);
            return;

        case SIG_ACT_STOP:
            sched_signal_stop(sig);
            sched_schedule();
            /*
             * Resumed by SIGCONT.  A concurrent SIGKILL may have marked us
             * for exit while stopped; never return to user mode then.
             */
            if (t->exit_requested)
                sched_exit(p->exit_status);
            break;

        case SIG_ACT_CONTINUE:
            sched_signal_continue();
            break;

        case SIG_ACT_IGNORE:
        default:
            break;
        }
    }
}

/*
 * Read/install the disposition of @sig in the current process
 * (SYS_SIGACTION).  SIGKILL/SIGSTOP are refused; the caller validates the
 * user struct and its flags.  Takes sched_state_lock for the shared table.
 */
int sched_sigaction(int sig, const struct k_sigaction *newact,
                    struct k_sigaction *oldact)
{
    sched_task_t *t = this_cpu()->current;
    process_t *p = t ? t->proc : NULL;
    uint32_t flags;

    if (!p || !signal_valid(sig) || signal_uncatchable(sig))
        return -EINVAL;

    spin_lock_irqsave(&sched_state_lock, &flags);
    if (oldact)
        *oldact = p->sig_actions[sig];
    if (newact)
        p->sig_actions[sig] = *newact;
    spin_unlock_irqrestore(&sched_state_lock, flags);
    return 0;
}

/*
 * Force @sig on the current process and unblock it: used when a sigreturn
 * frame is unreadable or corrupt, so the process dies with SIGSEGV instead
 * of looping in the trampoline (kernel panic is never an option).
 */
void sched_signal_force(int sig)
{
    sched_task_t *t = this_cpu()->current;
    uint32_t flags;

    if (!t || !t->proc || !signal_valid(sig))
        return;

    spin_lock_irqsave(&sched_state_lock, &flags);
    t->sig_blocked = signal_block_del(t->sig_blocked, sig);
    /*
     * An ignored forced signal would be discarded: reset it to the
     * default action (Linux force_sig_info does the same), so a corrupt
     * sigreturn frame always kills unless the user catches SIGSEGV.
     */
    if (t->proc->sig_actions[sig].handler == SIG_IGN)
        t->proc->sig_actions[sig].handler = SIG_DFL;
    t->proc->sig_pending |= signal_mask(sig);
    spin_unlock_irqrestore(&sched_state_lock, flags);
}

int sched_find_process(uint32_t pid, process_t **out)
{
    uint32_t flags;
    int saw_non_leader = 0;
    int rc = -ESRCH;

    if (!out)
        return -EINVAL;
    *out = NULL;

    spin_lock_irqsave(&sched_state_lock, &flags);
    for (sched_task_t *t = all_tasks; t; t = t->all_next)
    {
        process_t *p = t->proc;

        if (!p || t->pid != pid)
            continue;
        if (p->pid != pid)
        {
            /* A thread id was named, not the process identity. */
            saw_non_leader = 1;
            continue;
        }
        if (!process_try_reference(p))
            continue;
        if (p->has_exited)
        {
            process_dereference(p);
            rc = -ESRCH;
        }
        else
        {
            *out = p;
            rc = 0;
        }
        break;
    }
    spin_unlock_irqrestore(&sched_state_lock, flags);

    if (rc == -ESRCH && saw_non_leader)
        return -EINVAL;
    return rc;
}

void sched_visit_tasks(sched_task_visit_fn fn, void *ctx)
{
    uint32_t flags;

    if (!fn)
        return;

    spin_lock_irqsave(&sched_state_lock, &flags);
    for (sched_task_t *t = all_tasks; t; t = t->all_next)
        (void)fn(ctx, t->proc, t);
    spin_unlock_irqrestore(&sched_state_lock, flags);
}

void sched_sleep(uint32_t ticks)
{
    struct cpu *c = this_cpu();
    sched_task_t *cur = c->current;
    if (!cur)
        return;

    uint32_t flags;
    spin_lock_irqsave(&sched_state_lock, &flags);

    cur->wake_tick = __atomic_load_n(&system_ticks, __ATOMIC_RELAXED) + ticks;
    cur->state = TASK_BLOCKED;
    cur->sleep_next = sleep_head;
    sleep_head = cur;

    spin_unlock_irqrestore(&sched_state_lock, flags);

    sched_schedule();
}

uint64_t sched_get_ticks(void)
{
    return __atomic_load_n(&monotonic_ticks, __ATOMIC_RELAXED);
}

sched_task_t *sched_get_current(void)
{
    return this_cpu()->current;
}

/*
 * Task-exit IPC cleanup: a server that owes a reply must never leave its
 * caller blocked forever.  Shared by the normal exit path and (for
 * forced retirements) exit_group.
 */
static void task_cleanup_ipc(sched_task_t *t)
{
    ipc_abort_pending_reply(t);
}

void sched_exit(int status)
{
    struct cpu *c = this_cpu();
    sched_task_t *cur = c->current;
    process_t *proc = cur->proc;

    task_cleanup_ipc(cur);

    /*
     * Thread-local storage (i386 %gs): the LDT entry of this thread is
     * dead with it.  Before the process reference is dropped below --
     * the last thread's exit frees the process and its LDT.
     */
    arch_thread_exit_tls(cur);

    /*
     * CLONE_CHILD_CLEARTID / set_tid_address: clear the tid word the
     * joiner watches and wake its futex waiters.  This runs before the
     * process state is torn down, while the address space is still the
     * active one (the physical futex key is computed from it).
     */
    if (cur->clear_child_tid)
    {
        int *tidptr = cur->clear_child_tid;

        cur->clear_child_tid = NULL;
        futex_clear_tid(tidptr);
    }

    uint32_t flags;
    spin_lock_irqsave(&sched_state_lock, &flags);

    /*
     * Never leave a dead task linked in a wait queue: a waker would pop
     * it and wake a zombie.
     */
    if (cur->wait_queue && cur->state == TASK_BLOCKED)
        wq_remove(cur->wait_queue, cur);

    /* Defensive: never leave a dead task on the timeout list. */
    timeout_disarm(cur);

    if (proc)
    {
        /*
         * The process status is the group's when exit_group() set it,
         * otherwise the last thread to exit decides (POSIX: the process
         * exits when its last thread does).
         */
        if (!proc->group_exit)
            proc->exit_status = status;

        /* Drops this thread's reference; the last one marks the
         * process waitable and keeps the leader zombie for the parent. */
        if (process_detach_thread(proc))
        {
            /* Tell the parent before orphans are reparented to init. */
            notify_parent_locked(proc, SIGCHLD);

            /*
             * Orphan reparenting: adopt any remaining children (alive or
             * zombie) to init so they can still be reaped instead of
             * leaking forever.
             */
            if (proc->pid != SCHED_INIT_PID)
            {
                for (sched_task_t *t = all_tasks; t; t = t->all_next)
                {
                    if (t->proc && t->proc->parent_pid == proc->pid)
                        t->proc->parent_pid = SCHED_INIT_PID;
                }
            }
        }
    }

    cur->state = TASK_ZOMBIE;
    cur->exit_requested = 0;
    spin_unlock_irqrestore(&sched_state_lock, flags);

    sched_schedule();

    panic("SCHED: System idle after last task exit");
}

/*
 * Retire every thread of @proc except @cur.
 *
 * Threads that are not running are marked zombie and detached on the spot:
 * they are never scheduled again (the scheduler skips zombies) and wait()
 * skips them.  Threads that are running -- on another CPU -- are flagged
 * with exit_requested and woken if blocked; the timer tick and the syscall
 * return path make them exit.  Forcibly freeing a stack that is mid-syscall
 * could abandon a held lock, so running threads always exit themselves.
 *
 * Returns once no other thread of @proc is on a CPU any more.
 */
static void retire_other_threads(process_t *proc, sched_task_t *cur)
{
    for (;;)
    {
        int running = 0;
        sched_task_t *retired = NULL;
        sched_task_t *reply_to = NULL;
        uint32_t reply_tid = 0;
        uint64_t reply_token = 0;
        object_header_t *reply_obj = NULL;
        uint32_t flags;

        spin_lock_irqsave(&sched_state_lock, &flags);

        for (sched_task_t *t = all_tasks; t; t = t->all_next)
        {
            if (t == cur || t->proc != proc || t->state == TASK_ZOMBIE)
                continue;

            /*
             * A thread currently executing on a CPU or holding a stack-pinned
             * IPC v2 wait record must unwind cooperatively so its stack node
             * is unlinked under ep->lock and pinned refs are released cleanly.
             */
            if (t->on_cpu != 0 || t->ipc_wait_active != NULL)
            {
                t->exit_requested = 1;
                if (t->state == TASK_BLOCKED)
                {
                    if (t->wait_queue)
                        wq_remove(t->wait_queue, t);
                    else
                        sleep_remove(t);
                    timeout_disarm(t);
                    t->ipc_status = (uint32_t)(-EINTR);
                    t->state = TASK_READY;
                    if (t->on_cpu == 0)
                        enqueue_on(pick_cpu(), t);
                }
                running++;
                continue;
            }

            /*
             * Off-CPU thread: unlink from EVERY scheduler list (wait queue,
             * sleep list, timeout list, run queue) before retiring so no
             * timer tick or waker can ever touch a retired zombie.
             */
            if (t->wait_queue)
                wq_remove(t->wait_queue, t);
            sleep_remove(t);
            timeout_disarm(t);
            rq_remove_task(t);

            reply_to = t->ipc_reply_to;
            reply_tid = t->ipc_reply_tid;
            reply_token = t->ipc_reply_token;
            reply_obj = t->ipc_reply_object;
            t->ipc_reply_to = NULL;
            t->ipc_reply_tid = 0;
            t->ipc_reply_token = 0;
            t->ipc_reply_object = NULL;

            t->state = TASK_ZOMBIE;
            t->exit_requested = 0;
            retired = t;
            break;
        }

        spin_unlock_irqrestore(&sched_state_lock, flags);

        if (retired)
        {
            /*
             * Finish IPC reply abort and TLS teardown outside
             * sched_state_lock to preserve lock ordering.  @proc is still
             * pinned by @cur, so @retired cannot be reaped yet.
             */
            if (reply_token != 0)
                ipc_abort_reply_v2_parts(reply_obj, reply_token);
            else if (reply_to || reply_obj)
                ipc_abort_reply_parts(reply_to, reply_tid, reply_obj);
            arch_thread_exit_tls(retired);
            process_detach_thread(proc);
            continue;
        }

        if (!running)
            return;

        /* Let the flagged threads run and die. */
        sched_schedule();
    }
}

/*
 * exit_group(2): every thread of the process dies.
 *
 * The caller sets the group status, retires the other threads and then
 * exits like a normal thread; when it is the last one the process becomes
 * waitable with that status.
 */
void sched_exit_group(int status)
{
    sched_task_t *cur = this_cpu()->current;
    process_t *proc = cur ? cur->proc : NULL;

    if (!proc)
    {
        sched_exit(status);
        return;
    }

    proc->group_exit = 1;
    proc->exit_status = status;

    if (!cur->exit_requested)
        retire_other_threads(proc, cur);

    sched_exit(status);
}

/*
 * exec(2) replaces the whole process: de-thread it first.  The caller
 * keeps running, every other thread is retired.  If the caller was not
 * the leader, the leader's zombie task stays behind as the process
 * identity -- getpid() keeps returning the original thread-group id and
 * the parent's wait() still finds the process -- until the process
 * eventually exits and is reaped.
 */
void sched_de_thread(sched_task_t *cur)
{
    if (!cur || !cur->proc)
        return;

    retire_other_threads(cur->proc, cur);
}

uint32_t sched_alloc_pid(void)
{
    uint32_t flags;
    uint32_t cand;

    spin_lock_irqsave(&sched_state_lock, &flags);

    for (;;)
    {
        cand = next_pid++;
        if (next_pid > 0x7FFFFFFFu)
            next_pid = SCHED_FIRST_DYNAMIC_PID;

        int in_use = 0;
        for (sched_task_t *t = all_tasks; t; t = t->all_next)
        {
            if (t->pid == cand || (t->proc && t->proc->pid == cand))
            {
                in_use = 1;
                break;
            }
        }
        if (!in_use)
            break;
    }

    spin_unlock_irqrestore(&sched_state_lock, flags);
    return cand;
}
