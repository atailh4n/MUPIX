// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include "kernel/sched.h"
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
static uint32_t next_pid = 1;
static uint32_t next_cpu_rr;

/* PID of the first user process, recorded when it is created (init_pid). */
static uint32_t first_user_pid;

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
    idle->pid = sched_alloc_pid();
    /*
     * Every thread belongs to a process, kernel-only ones included: the
     * idle task's process has no address space (page_dir 0 = kernel
     * directory), no handle table, root credentials and cwd "/".
     */
    idle->proc = process_create(idle->pid);
    if (!idle->proc)
        panic("SCHED: Failed to allocate idle process");
    /* "idle0", "idle1", ...: one per CPU, readable in ps. */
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

    uint32_t flags;
    spin_lock_irqsave(&sched_state_lock, &flags);
    idle->all_next = all_tasks;
    all_tasks = idle;
    spin_unlock_irqrestore(&sched_state_lock, flags);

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

    if (c->need_resched)
        sched_schedule();
}

int sched_wait_child(int *status)
{
    struct cpu *c = this_cpu();
    sched_task_t *cur = c->current;
    process_t *cur_proc = cur ? cur->proc : NULL;

    if (!cur_proc)
        return -1;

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

            has_child = 1;

            if (!p->has_exited)
                continue;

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
            return -1;

        if (cur->exit_requested)
            return -EINTR;

        sched_schedule();
    }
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
 * locked kernel section.  A blocked thread must therefore be made
 * runnable; a running one is already on a CPU and only needs the flag.
 */
static void wake_for_exit(sched_task_t *t)
{
    t->exit_requested = 1;

    if (t->state != TASK_BLOCKED)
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

int sched_kill_process(int pid, int sig)
{
    struct cpu *c = this_cpu();
    sched_task_t *self = c->current;
    process_t *target = NULL;
    uint32_t flags;
    int rc = 0;

    if (!self || !self->proc)
        return -ESRCH;
    if (pid <= 0)
        return -ESRCH; /* the process-group forms do not exist here */
    /*
     * PID 1 is the boot CPU's idle task, not user-space init, and is always
     * refused: there is no capability that could authorize killing it.
     */
    if (pid == 1)
        return -EPERM;
    if (sig < 0 || (sig != 0 && sig != 9 && sig != 15))
        return -EINVAL;

    spin_lock_irqsave(&sched_state_lock, &flags);

    /*
     * @pid names a process (its thread-group id) or any of its threads; a
     * tid is how Linux's kill() behaves too, and ps prints the process id
     * on every thread row.  Either way the whole process is the target.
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

    /* Protect init and every kernel thread (including AP idle tasks). */
    if (target->pid == init_pid() || target->page_dir == 0)
    {
        rc = -EPERM;
        goto out;
    }

    if (self->proc->uid != 0 && self->proc->uid != target->uid)
    {
        rc = -EPERM;
        goto out;
    }

    /* Existence/permission check only, or nothing left to change. */
    if (sig == 0 || target->has_exited)
        goto out;

    /*
     * The whole thread group dies with the signal's status.  group_exit
     * makes sched_exit() keep this status instead of the last thread's own
     * exit code.  128+sig is the shell convention for a signal death;
     * POSIX wait-status encoding is not implemented.
     */
    target->group_exit = 1;
    target->exit_status = 128 + sig;

    for (sched_task_t *t = all_tasks; t; t = t->all_next)
    {
        if (t->proc != target || t->state == TASK_ZOMBIE)
            continue;
        wake_for_exit(t);
    }

out:
    spin_unlock_irqrestore(&sched_state_lock, flags);
    return rc;
}

int sched_snapshot_procs(mupix_proc_info_t *out, int max)
{
    int n = 0;
    uint32_t flags;

    if (!out || max <= 0)
        return 0;

    spin_lock_irqsave(&sched_state_lock, &flags);

    for (sched_task_t *t = all_tasks; t && n < max; t = t->all_next)
    {
        process_t *p = t->proc;

        memset(&out[n], 0, sizeof(out[n]));
        out[n].pid = (int)(p ? p->pid : t->pid);
        out[n].tid = (int)t->pid;
        out[n].uid = p ? p->uid : 0;
        out[n].state = (uint32_t)t->state;
        if (p)
            memcpy(out[n].comm, p->comm, PROCESS_COMM_LEN);
        out[n].comm[PROCESS_COMM_LEN - 1] = '\0';
        n++;
    }

    spin_unlock_irqrestore(&sched_state_lock, flags);
    return n;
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
            /*
             * Orphan reparenting: adopt any remaining children (alive or
             * zombie) to init so they can still be reaped instead of
             * leaking forever.
             */
            const uint32_t adopter = init_pid();
            if (adopter != 0 && proc->pid != adopter)
            {
                for (sched_task_t *t = all_tasks; t; t = t->all_next)
                {
                    if (t->proc && t->proc->parent_pid == proc->pid)
                        t->proc->parent_pid = adopter;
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
        object_header_t *reply_obj = NULL;
        uint32_t flags;

        spin_lock_irqsave(&sched_state_lock, &flags);

        for (sched_task_t *t = all_tasks; t; t = t->all_next)
        {
            if (t == cur || t->proc != proc || t->state == TASK_ZOMBIE)
                continue;

            if (t->on_cpu != 0)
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
            reply_obj = t->ipc_reply_object;
            t->ipc_reply_to = NULL;
            t->ipc_reply_tid = 0;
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
            if (reply_to || reply_obj)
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
        if (cand == 0 || cand > 0x7FFFFFFFu)
        {
            next_pid = 2;
            cand = next_pid++;
        }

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

/*
 * Record init's PID.  Called once, by arch_start_init() (kernel/mm/sched.c
 * owns the PID counter, the arch-specific spawn lives in arch/<arch>).
 */
void sched_set_init_pid(uint32_t pid)
{
    __atomic_store_n(&first_user_pid, pid, __ATOMIC_RELAXED);
}

uint32_t init_pid(void)
{
    return __atomic_load_n(&first_user_pid, __ATOMIC_RELAXED);
}

/* ------------------------------------------------------------------ */
/* Diagnostic dump                                                     */
/* ------------------------------------------------------------------ */

static const char *state_name(task_state_t s)
{
    switch (s)
    {
        case TASK_RUNNING: return "RUNNING";
        case TASK_READY:   return "READY";
        case TASK_BLOCKED: return "SLEEP";
        case TASK_ZOMBIE:  return "ZOMBIE";
    }
    return "?";
}

/* Print @s left-aligned in a @width column (never truncates @s). */
static void dump_str_pad(const char *s, int width)
{
    int n = 0;

    while (s && s[n])
    {
        console_putc(s[n]);
        n++;
    }
    while (n++ < width)
        console_putc(' ');
}

/* Decimal digits of @v (at least one). */
static int dec_digits(uint32_t v)
{
    int n = 1;

    while (v >= 10)
    {
        v /= 10;
        n++;
    }
    return n;
}

/* Print @value in decimal, left-aligned in a @width column. */
static void dump_dec_pad(uint32_t value, int width)
{
    int n = dec_digits(value);

    console_putdec(value);
    while (n++ < width)
        console_putc(' ');
}

/*
 * ps: one row per THREAD.
 *
 *   PID    thread-group id (the process)
 *   TID    thread id (equal to PID for the leader)
 *   COMM   the process's executable basename; every thread of one
 *          process shows the same name
 *   STATE  scheduler state
 *   CPU    index of the CPU running the thread, '-' if none
 *
 * The old separate "CPU CURRENT" section is folded into this table: a
 * running thread has on_cpu set, so the task each CPU runs is exactly the
 * row naming that CPU.  PIDs are decimal now (they used to be raw
 * pointer-width hex).
 */
void sched_dump(void)
{
    struct dump_row
    {
        uint32_t pid;
        uint32_t tid;
        uint32_t on_cpu;
        task_state_t state;
        char comm[PROCESS_COMM_LEN];
    };
    struct dump_row rows[64];
    int count = 0;
    uint32_t flags;

    /*
     * Snapshot under sched_state_lock, then release before calling console
     * I/O so we never nest console_lock under sched_state_lock or stall
     * other CPUs on serial output.
     */
    spin_lock_irqsave(&sched_state_lock, &flags);
    for (sched_task_t *node = all_tasks; node && count < 64;
         node = node->all_next)
    {
        rows[count].pid = node->proc ? node->proc->pid : node->pid;
        rows[count].tid = node->pid;
        rows[count].on_cpu = node->on_cpu;
        rows[count].state = node->state;
        if (node->proc)
            memcpy(rows[count].comm, node->proc->comm, PROCESS_COMM_LEN);
        else
        {
            rows[count].comm[0] = '-';
            rows[count].comm[1] = '\0';
        }
        rows[count].comm[PROCESS_COMM_LEN - 1] = '\0';
        count++;
    }
    spin_unlock_irqrestore(&sched_state_lock, flags);

    console_puts("PID      TID      COMM             STATE   CPU\n");
    for (int i = 0; i < count; i++)
    {
        dump_dec_pad(rows[i].pid, 9);
        dump_dec_pad(rows[i].tid, 9);
        dump_str_pad(rows[i].comm, 17);
        dump_str_pad(state_name(rows[i].state), 8);
        if (rows[i].on_cpu)
            console_putdec(rows[i].on_cpu - 1);
        else
            console_putc('-');
        console_puts("\n");
    }
}
