/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_AMD64_TLS_H
#define ARCH_AMD64_TLS_H

#include <stdint.h>
#include <arch/io.h>

/*
 * amd64 per-thread TLS via IA32_FS_BASE MSR (0xC0000100).
 */

#define MSR_IA32_FS_BASE        0xC0000100u
#define MSR_IA32_GS_BASE        0xC0000101u
#define MSR_IA32_KERNEL_GS_BASE 0xC0000102u

struct process;
struct sched_task;

static inline void arch_write_fs_base(uint64_t base)
{
    wrmsr64(MSR_IA32_FS_BASE, base);
}

static inline void arch_process_init_tls(struct process *p) { (void)p; }
static inline void arch_process_clone_tls(struct process *child,
                                          struct process *parent)
{
    (void)child;
    (void)parent;
}
static inline void arch_thread_exit_tls(struct sched_task *t) { (void)t; }

#endif /* ARCH_AMD64_TLS_H */
