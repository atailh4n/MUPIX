/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_DAG_RUN_H
#define KERNEL_DAG_RUN_H

#include <kernel/dag.h>

/*
 * Scheduler-backed DAG execution (kernel/dag/dag_run.c).
 *
 * dag_run() dispatches every ready root as a kernel task, and each
 * finishing node dispatches its newly ready dependents, so independent
 * branches run in parallel on the CPUs the round-robin scheduler picks.
 * dag_wait() returns when every node has finished.
 *
 * One graph runs at a time: dag_wait() releases the runtime for the next
 * one.  There is no user-space API yet (no syscalls): a userland DAG
 * object with create/add/wait syscalls is future work.
 */

void dag_run(struct dag *d);
void dag_wait(struct dag *d);

/* Boot demo: a diamond and an 8-node two-layer graph with a join. */
void dag_demo(void);

#endif /* KERNEL_DAG_RUN_H */
