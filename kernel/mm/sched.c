#include "kernel/sched.h"
#include <kernel/kmalloc.h>
#include <kernel/object.h>
#include <kernel/panic.h>
#include <kernel/shmem.h>
#include <arch/paging.h>
#include <arch/percpu.h>
#include <arch/spinlock.h>
#include <arch/task.h>
#include <kernel/console.h>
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
static volatile uint32_t system_ticks;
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

sched_task_t *sched_wq_pop(wait_queue_t *wq)
{
    sched_task_t *t;
    uint32_t flags;

    spin_lock_irqsave(&sched_state_lock, &flags);
    t = wq->head;
    if (t)
    {
        wq->head = t->wait_next;
        if (!wq->head)
            wq->tail = NULL;
        t->wait_next = NULL;
        t->wait_queue = NULL;
    }
    spin_unlock_irqrestore(&sched_state_lock, flags);
    return t;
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
    sched_task_t *idle = (sched_task_t *)kmalloc(sizeof(sched_task_t));
    if (!idle)
        panic("SCHED: Failed to allocate idle task descriptor");

    memset(idle, 0, sizeof(*idle));
    idle->pid = sched_alloc_pid();
    idle->uid = 0;
    idle->gid = 0;
    strcpy(idle->cwd, "/");
    idle->state = TASK_RUNNING;
    idle->priority = 1;
    idle->time_slice = 10;
    idle->page_dir = 0; /* kernel address space */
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
        enqueue_on(pick_cpu(), done);

    spin_unlock_irqrestore(&sched_state_lock, flags);
}

void sched_schedule(void)
{
    struct cpu *c = this_cpu();
    const uint32_t flags = irq_disable_save();

    sched_task_t *prev = c->current;
    sched_task_t *next = take_next(c);

    spin_lock(&c->queue_lock);

    if (!next)
        next = c->idle;

    if (next == prev)
    {
        c->need_resched = 0;
        spin_unlock(&c->queue_lock);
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

    spin_unlock(&c->queue_lock);

    if (next->kernel_stack_top)
        tss_set_stack(next->kernel_stack_top);

    /*
     * Every address space maps the kernel half, so CR3 can be switched
     * before the stack switch.  This is per CPU: paging_switch() updates
     * this CPU's page_dir field and CR3 only.
     */
    paging_switch(next->page_dir);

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
void sched_tick(void)
{
    struct cpu *c = this_cpu();

    const uint32_t now =
        __atomic_add_fetch(&system_ticks, 1, __ATOMIC_RELAXED);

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
                t->state = TASK_READY;
            /* Still on a CPU: its finisher will queue it. */
            if (t->on_cpu == 0)
                enqueue_on(pick_cpu(), t);
        }
        else
        {
            pp = &t->sleep_next;
        }
    }

    spin_unlock_irqrestore(&sched_state_lock, flags);

    sched_task_t *cur = c->current;
    if (!cur)
        return;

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
    if (!cur)
        return -1;

    int has_child = 0;

    for (;;)
    {
        sched_task_t *victim = NULL;
        uint32_t flags;

        spin_lock_irqsave(&sched_state_lock, &flags);

        sched_task_t **pp = &all_tasks;
        while (*pp)
        {
            sched_task_t *t = *pp;

            if (t != cur && t->parent_pid == cur->pid)
            {
                has_child = 1;

                if (t->state == TASK_ZOMBIE || t->has_exited)
                {
                    /*
                     * Never destroy an address space or handle table
                     * while the zombie still runs on a CPU: on_cpu is
                     * cleared only after its CR3 switch is complete.
                     */
                    if (t->on_cpu == 0)
                    {
                        *pp = t->all_next;
                        victim = t;
                        break;
                    }
                }
            }

            pp = &t->all_next;
        }

        spin_unlock_irqrestore(&sched_state_lock, flags);

        if (victim)
        {
            const int pid = (int)victim->pid;
            if (status)
                *status = victim->exit_status;

            /*
             * Ordering: on_cpu == 0 (seen under the lock) means the
             * zombie switched away for good, so its page directory is
             * not in any CR3 and its kernel stack is unused.  Freeing is
             * safe here, on any CPU.
             *
             * Shared-memory mappings must be released BEFORE the
             * directory: their PTEs point at frames owned by the shm
             * object, and destroy_dir would pmm_free those frames.
             */
            task_release_mappings(victim, victim->page_dir);
            paging_destroy_dir(victim->page_dir);
            kfree((void *)(uintptr_t)victim->stack_base);
            kfree(victim->user_regs);

            if (victim->objects)
            {
                object_handle_table_destroy(victim->objects);
                kfree(victim->objects);
            }

            kfree(victim);
            return pid;
        }

        if (!has_child)
            return -1;

        sched_schedule();
    }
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
    return __atomic_load_n(&system_ticks, __ATOMIC_RELAXED);
}

sched_task_t *sched_get_current(void)
{
    return this_cpu()->current;
}

void sched_exit(int status)
{
    struct cpu *c = this_cpu();
    sched_task_t *cur = c->current;

    /*
     * Never leave a caller of a pending call blocked forever: this task
     * was its server.  sched_wq_abort removes it from the reply queue and
     * wakes it with an error.  The endpoint reference taken when the call
     * was received is dropped afterwards.
     */
    if (cur->ipc_reply_to)
    {
        sched_wq_abort(cur->ipc_reply_to, -1);
        cur->ipc_reply_to = NULL;
    }
    if (cur->ipc_reply_object)
    {
        object_dereference(cur->ipc_reply_object);
        cur->ipc_reply_object = NULL;
    }

    uint32_t flags;
    spin_lock_irqsave(&sched_state_lock, &flags);

    /*
     * Never leave a dead task linked in a wait queue: a waker would pop
     * it and wake a zombie.  A task normally exits RUNNING, but this also
     * covers a task killed while blocked (no kill exists yet).
     */
    if (cur->wait_queue && cur->state == TASK_BLOCKED)
        wq_remove(cur->wait_queue, cur);

    cur->exit_status = status;
    cur->has_exited = 1;
    cur->state = TASK_ZOMBIE;
    spin_unlock_irqrestore(&sched_state_lock, flags);

    sched_schedule();

    panic("SCHED: System idle after last task exit");
}

uint32_t sched_alloc_pid(void)
{
    return __atomic_fetch_add(&next_pid, 1, __ATOMIC_RELAXED);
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

static void dump_dec(uint32_t value)
{
    char buf[10];
    int i = 0;

    if (value == 0)
    {
        console_putc('0');
        return;
    }

    while (value > 0 && i < (int)sizeof(buf))
    {
        buf[i++] = (char)('0' + (value % 10));
        value /= 10;
    }

    while (i > 0)
        console_putc(buf[--i]);
}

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

void sched_dump(void)
{
    const uint32_t n = cpu_count();

    console_puts("CPU CURRENT\n");
    for (uint32_t i = 0; i < n; i++)
    {
        struct cpu *c = &cpus[i];
        if (!c->online)
            continue;

        sched_task_t *t = c->current;
        console_puts("0x"); dump_dec(i);
        console_puts("  PID 0x"); console_put_hex(t ? t->pid : 0);
        console_puts(" "); console_puts(t ? state_name(t->state) : "-");
        console_puts("\n");
    }

    console_puts("PID  STATE   CPU\n");

    uint32_t flags;
    spin_lock_irqsave(&sched_state_lock, &flags);

    for (sched_task_t *node = all_tasks; node; node = node->all_next)
    {
        console_puts("0x"); console_put_hex(node->pid); console_puts(" ");
        console_puts(state_name(node->state));
        console_puts("  ");
        if (node->on_cpu)
            dump_dec(node->on_cpu - 1);
        else
            console_putc('-');
        console_puts("\n");
    }

    spin_unlock_irqrestore(&sched_state_lock, flags);
}
