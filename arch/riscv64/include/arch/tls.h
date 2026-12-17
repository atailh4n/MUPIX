/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_RISCV64_TLS_H
#define ARCH_RISCV64_TLS_H

/*
 * riscv64 has no kernel-side TLS setup: the thread pointer lives in tp,
 * is saved/restored by the trap frame, and is set by the user runtime
 * (musl) or by clone(CLONE_SETTLS).  These hooks exist so the generic
 * process/scheduler code stays architecture-independent.
 */

struct process;
struct sched_task;

static inline void arch_process_init_tls(struct process *p) { (void)p; }
static inline void arch_process_clone_tls(struct process *child,
                                          struct process *parent)
{
    (void)child;
    (void)parent;
}
static inline void arch_thread_exit_tls(struct sched_task *t) { (void)t; }

#endif /* ARCH_RISCV64_TLS_H */
