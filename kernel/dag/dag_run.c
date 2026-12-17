// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/dag.h>
#include <kernel/dag_run.h>
#include <kernel/console.h>
#include <kernel/sched.h>
#include <kernel/task.h>
#include <arch/percpu.h>
#include <arch/spinlock.h>
#include <string.h>

/*
 * Scheduler-backed DAG execution (kernel/include/kernel/dag_run.h).
 *
 * DISPATCH
 *  The graph state (pending counts, started/finished flags) is protected
 *  by one spinlock, dag_run_lock.  A node is handed to exactly one worker
 *  by pushing its index on a dispatch ring and creating one kernel task
 *  per pushed index; a worker pops one index and runs that node.  Workers
 *  are identical, so which task pops which index does not matter.
 *
 *  task_create() places a new task round-robin across the online CPUs, so
 *  the branches of a graph spread over the CPUs and a join node is only
 *  dispatched once every branch has finished.
 *
 * WAITING
 *  dag_wait() is a poll-yield loop: it calls sched_schedule() until the
 *  finished counter reaches the node count.  This is the simplest correct
 *  form here because the caller can be the boot/idle task (the demo runs
 *  from kernel_main before init exists), which has no wait-queue state of
 *  its own; the graph is small and bounded, so polling costs little.
 *
 *  A node worker exits with task_exit() when it is done.  The demo is a
 *  one-shot boot facility, so those kernel tasks are not reaped (the boot
 *  task never waits on them); their descriptors stay on the global task
 *  list as zombies, which is harmless and bounded.
 */

struct dag_run
{
    struct dag *dag;
    spinlock_t lock;
    uint32_t dispatch[DAG_MAX_NODES];
    uint32_t head;
    uint32_t tail;
    uint32_t finished;
    volatile uint32_t done;
    volatile uint32_t cpu_mask;
    volatile uint32_t active;
};

static struct dag_run run;

static void dag_node_task(void);

/* Caller holds run.lock. */
static void dispatch_push(struct dag_run *r, uint32_t node)
{
    r->dispatch[r->tail % DAG_MAX_NODES] = node;
    r->tail++;
}

/* Caller holds run.lock. */
static uint32_t dispatch_pop(struct dag_run *r)
{
    const uint32_t node = r->dispatch[r->head % DAG_MAX_NODES];

    r->head++;
    return node;
}

void dag_run(struct dag *d)
{
    uint32_t ready[DAG_MAX_NODES];
    uint32_t flags;
    uint32_t n;

    if (!d || d->count == 0)
        return;

    spin_lock_irqsave(&run.lock, &flags);

    if (run.active)
    {
        spin_unlock_irqrestore(&run.lock, flags);
        return;
    }

    run.dag = d;
    run.head = 0;
    run.tail = 0;
    run.finished = 0;
    run.done = 0;
    run.cpu_mask = 0;
    run.active = 1;

    n = dag_ready(d, ready, DAG_MAX_NODES);
    for (uint32_t i = 0; i < n; i++)
    {
        dag_mark_started(d, ready[i]);
        dispatch_push(&run, ready[i]);
    }

    spin_unlock_irqrestore(&run.lock, flags);

    for (uint32_t i = 0; i < n; i++)
        task_create(dag_node_task);
}

void dag_wait(struct dag *d)
{
    uint32_t flags;

    if (!d)
        return;

    while (!__atomic_load_n(&run.done, __ATOMIC_ACQUIRE))
        sched_schedule();

    spin_lock_irqsave(&run.lock, &flags);
    run.active = 0;
    spin_unlock_irqrestore(&run.lock, flags);
}

static void dag_node_task(void)
{
    uint32_t flags;
    uint32_t index;
    struct dag *d;
    struct dag_node *node;
    uint32_t ready;
    const uint32_t cpu = this_cpu()->index;

    spin_lock_irqsave(&run.lock, &flags);
    index = dispatch_pop(&run);
    d = run.dag;
    spin_unlock_irqrestore(&run.lock, flags);

    node = &d->nodes[index];
    node->start_tick = (uint32_t)sched_get_ticks();

    if (node->entry)
        node->entry();

    node->end_tick = (uint32_t)sched_get_ticks();

    spin_lock_irqsave(&run.lock, &flags);
    ready = dag_mark_finished(d, index);
    run.finished++;
    __atomic_fetch_or(&run.cpu_mask, 1u << cpu, __ATOMIC_RELAXED);
    if (run.finished >= d->count)
        __atomic_store_n(&run.done, 1, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&run.lock, flags);

    for (uint32_t i = 0; i < DAG_MAX_NODES; i++)
    {
        if (!(ready & (1u << i)))
            continue;

        /*
         * Mark started and queue the index before creating the task: the
         * worker may run (on another CPU) as soon as task_create returns,
         * and it must find its dispatch entry.
         */
        spin_lock_irqsave(&run.lock, &flags);
        dag_mark_started(d, i);
        dispatch_push(&run, i);
        spin_unlock_irqrestore(&run.lock, flags);

        task_create(dag_node_task);
    }

    task_exit(0);
}

/* ------------------------------------------------------------------ */
/* Boot demo                                                           */
/* ------------------------------------------------------------------ */

/* One line built in a local buffer so CPUs never interleave mid-line. */
struct line
{
    char buf[96];
    uint32_t len;
};

static void line_init(struct line *l, const char *s)
{
    l->len = 0;
    l->buf[0] = '\0';
    while (*s && l->len + 1 < sizeof(l->buf))
        l->buf[l->len++] = *s++;
    l->buf[l->len] = '\0';
}

static void line_str(struct line *l, const char *s)
{
    while (*s && l->len + 1 < sizeof(l->buf))
        l->buf[l->len++] = *s++;
    l->buf[l->len] = '\0';
}

static void line_dec(struct line *l, uint32_t value)
{
    char digits[10];
    int n = 0;

    if (value == 0)
    {
        line_str(l, "0");
        return;
    }

    while (value > 0)
    {
        digits[n++] = (char)('0' + value % 10);
        value /= 10;
    }
    while (n > 0)
    {
        const char one[2] = { digits[--n], '\0' };

        line_str(l, one);
    }
}

static void line_flush(struct line *l)
{
    if (l->len + 1 < sizeof(l->buf))
    {
        l->buf[l->len++] = '\n';
        l->buf[l->len] = '\0';
    }
    console_puts(l->buf);
}

static void busy_ticks(uint32_t ticks)
{
    const uint64_t start = sched_get_ticks();

    while ((uint32_t)(sched_get_ticks() - start) < ticks)
        ;
}

/*
 * A demo node: print name/CPU/tick, occupy the CPU for @work_ticks
 * scheduler ticks, print again.  Every node needs its own no-argument
 * entry function because task entries take no argument.
 */
static void demo_body(const char *name, uint32_t work_ticks)
{
    struct line l;
    const uint32_t start = (uint32_t)sched_get_ticks();

    line_init(&l, "[dag] ");
    line_str(&l, name);
    line_str(&l, " start cpu=");
    line_dec(&l, this_cpu()->index);
    line_str(&l, " tick=");
    line_dec(&l, start);
    line_flush(&l);

    busy_ticks(work_ticks);

    line_init(&l, "[dag] ");
    line_str(&l, name);
    line_str(&l, " end   cpu=");
    line_dec(&l, this_cpu()->index);
    line_str(&l, " tick=");
    line_dec(&l, (uint32_t)sched_get_ticks());
    line_flush(&l);
}

#define DEMO_NODE(sym, label, work)                                            \
    static void sym(void)                                                      \
    {                                                                          \
        demo_body(label, work);                                                \
    }

/* Diamond A -> B, C -> D. */
DEMO_NODE(demo_a, "A", 1)
DEMO_NODE(demo_b, "B", 6)
DEMO_NODE(demo_c, "C", 6)
DEMO_NODE(demo_d, "D", 1)

/* Wide graph: n0 -> n1..n4 -> n5,n6 -> n7. */
DEMO_NODE(demo_n0, "n0", 1)
DEMO_NODE(demo_n1, "n1", 4)
DEMO_NODE(demo_n2, "n2", 3)
DEMO_NODE(demo_n3, "n3", 5)
DEMO_NODE(demo_n4, "n4", 2)
DEMO_NODE(demo_n5, "n5", 2)
DEMO_NODE(demo_n6, "n6", 2)
DEMO_NODE(demo_n7, "n7", 1)

static uint32_t popcount(uint32_t v)
{
    uint32_t n = 0;

    while (v)
    {
        v &= v - 1;
        n++;
    }
    return n;
}

/*
 * Check every edge against the recorded ticks: a dependent may only
 * start after its predecessor ended.  Also reports which CPUs ran nodes.
 */
static int demo_verify(struct dag *d, const char *title)
{
    const uint32_t mask = __atomic_load_n(&run.cpu_mask, __ATOMIC_RELAXED);
    uint32_t edges = 0;
    uint32_t passed = 0;
    struct line l;

    line_init(&l, "[dag] ");
    line_str(&l, title);
    line_str(&l, " edge checks:");
    line_flush(&l);

    for (uint32_t i = 0; i < d->count; i++)
    {
        const struct dag_node *from = &d->nodes[i];

        for (uint32_t k = 0; k < from->dependent_count; k++)
        {
            const uint32_t j = from->dependents[k];
            const struct dag_node *to = &d->nodes[j];
            const int ok = from->finished && to->started &&
                           from->end_tick <= to->start_tick;

            edges++;
            if (ok)
                passed++;

            line_init(&l, "[dag]   ");
            line_str(&l, from->name);
            line_str(&l, "->");
            line_str(&l, to->name);
            line_str(&l, ok ? " PASS" : " FAIL");
            line_str(&l, " end=");
            line_dec(&l, from->end_tick);
            line_str(&l, " start=");
            line_dec(&l, to->start_tick);
            line_flush(&l);
        }
    }

    line_init(&l, "[dag] ");
    line_str(&l, title);
    line_str(&l, ": ");
    line_dec(&l, passed);
    line_str(&l, "/");
    line_dec(&l, edges);
    line_str(&l, " edges PASS, cpus used:");
    for (uint32_t c = 0; c < 32; c++)
    {
        if (mask & (1u << c))
        {
            line_str(&l, " ");
            line_dec(&l, c);
        }
    }
    line_flush(&l);

    if (cpu_count() == 1)
        console_puts("[dag] 1 CPU online: parallelism was not observable\n");
    else if (popcount(mask) <= 1)
        console_puts("[dag] WARNING: several CPUs online but nodes ran on one\n");

    return passed == edges;
}

void dag_demo(void)
{
    struct dag g;
    int id[8];

    console_puts("[dag] dependency-aware scheduling demo\n");

    /* Diamond. */
    dag_init(&g);
    const int a = dag_add_node(&g, "A", demo_a);
    const int b = dag_add_node(&g, "B", demo_b);
    const int c = dag_add_node(&g, "C", demo_c);
    const int dd = dag_add_node(&g, "D", demo_d);
    dag_add_edge(&g, (uint32_t)a, (uint32_t)b);
    dag_add_edge(&g, (uint32_t)a, (uint32_t)c);
    dag_add_edge(&g, (uint32_t)b, (uint32_t)dd);
    dag_add_edge(&g, (uint32_t)c, (uint32_t)dd);

    dag_run(&g);
    dag_wait(&g);
    demo_verify(&g, "diamond");

    /* Eight nodes, two layers and a join: n0 -> n1..n4 -> n5,n6 -> n7. */
    dag_init(&g);
    for (int i = 0; i < 8; i++)
    {
        static void (*const fns[8])(void) = {
            demo_n0, demo_n1, demo_n2, demo_n3,
            demo_n4, demo_n5, demo_n6, demo_n7,
        };
        static const char *const names[8] = {
            "n0", "n1", "n2", "n3", "n4", "n5", "n6", "n7",
        };

        id[i] = dag_add_node(&g, names[i], fns[i]);
    }
    for (int i = 1; i <= 4; i++)
        dag_add_edge(&g, (uint32_t)id[0], (uint32_t)id[i]);
    dag_add_edge(&g, (uint32_t)id[1], (uint32_t)id[5]);
    dag_add_edge(&g, (uint32_t)id[2], (uint32_t)id[5]);
    dag_add_edge(&g, (uint32_t)id[3], (uint32_t)id[6]);
    dag_add_edge(&g, (uint32_t)id[4], (uint32_t)id[6]);
    dag_add_edge(&g, (uint32_t)id[5], (uint32_t)id[7]);
    dag_add_edge(&g, (uint32_t)id[6], (uint32_t)id[7]);

    dag_run(&g);
    dag_wait(&g);
    demo_verify(&g, "wide");

    console_puts("[dag] demo done\n");
}
