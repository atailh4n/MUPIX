/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_DAG_H
#define KERNEL_DAG_H

#include <stdint.h>

/**
 * Dependency-aware scheduling: a fixed-size task graph.
 *
 * A node has one predecessor counter (pending) and a list of its
 * dependents.  It becomes READY exactly when every predecessor has
 * finished (pending == 0), and a node runs at most once (started).
 *
 * This header and kernel/dag/dag.c are PURE: no scheduler calls, no
 * allocation, no console output.  They are compiled for the kernel on
 * every architecture and for the host test (tests/test_dag.c), which is
 * why nothing here may depend on arch headers.  The scheduler-backed
 * runner lives in kernel/dag/dag_run.c (kernel/include/kernel/dag_run.h).
 *
 * The graph is deliberately fixed-size: DAG_MAX_NODES is a compile-time
 * bound so the kernel demo needs no heap for the graph itself and the
 * cycle check is a bounded DFS.  There is no user-space API yet: exposing
 * a dag object plus syscalls (create, add node/edge, wait) is future work;
 * today the DAG is a kernel-internal facility used by the boot demo.
 */

#define DAG_MAX_NODES 32

struct dag_node
{
    uint32_t pending;        /* unfinished predecessors */
    uint32_t dependents[DAG_MAX_NODES];
    uint32_t dependent_count;
    void (*entry)(void);     /* work to run when the node is dispatched */
    const char *name;        /* short label for logs / the demo */
    volatile uint32_t finished;

    /*
     * 1 once the node has been handed to a worker.  The design note lists
     * the other fields but dag_ready()/dag_mark_started() need this bit:
     * a node with pending == 0 must not be dispatched twice.
     */
    uint32_t started;

    /* Scheduler ticks recorded around entry() by the runner. */
    uint32_t start_tick;
    uint32_t end_tick;
};

struct dag
{
    struct dag_node nodes[DAG_MAX_NODES];
    uint32_t count;
};

/** dag_init - Reset @d to an empty graph. */
void dag_init(struct dag *d);

/**
 * dag_add_node - Append a node named @name running @entry.
 * Returns its index, or -1 when the graph is full (DAG_MAX_NODES).
 */
int dag_add_node(struct dag *d, const char *name, void (*entry)(void));

/**
 * dag_add_edge - Add the dependency from -> to.
 *
 * Rejects (returns -1) an out-of-range index, a duplicate edge, a self
 * edge and any edge that would close a cycle.  Cycles are detected with
 * a bounded DFS from @to: the edge is legal iff @to cannot already reach
 * @from.  On success @to's pending count grows by one.
 */
int dag_add_edge(struct dag *d, uint32_t from, uint32_t to);

/**
 * dag_ready - Store the nodes that are ready to run in @out.
 *
 * A node is ready when pending == 0, it has not finished and it has not
 * started.  Returns how many indices were stored (at most @max; @out
 * should hold DAG_MAX_NODES entries to get them all).
 */
uint32_t dag_ready(struct dag *d, uint32_t out[], uint32_t max);

/** dag_mark_started - Record that node @i has been dispatched. */
void dag_mark_started(struct dag *d, uint32_t i);

/**
 * dag_mark_finished - Complete node @i and release its dependents.
 *
 * Decrements the pending count of every dependent and returns a bitmask
 * of the nodes that just became ready (bit n = node n).  Finishing a node
 * twice is a no-op returning 0.  The bitmask fits a uint32_t because
 * DAG_MAX_NODES is 32.
 */
uint32_t dag_mark_finished(struct dag *d, uint32_t i);

#endif /* KERNEL_DAG_H */
