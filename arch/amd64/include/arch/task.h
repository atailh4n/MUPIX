/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_AMD64_TASK_H
#define ARCH_AMD64_TASK_H

#include <stdint.h>
#include <arch/gdt.h>
#include <kernel/fb_console.h>

/* Context switch entry point (arch/amd64/boot/switch.S). */
void switch_to_task(uintptr_t *old_sp, uintptr_t new_sp);

struct sched_task;

void arch_fpu_init(void);
void arch_fpu_switch_out(struct sched_task *out);
void arch_fpu_sync(struct sched_task *t);
void arch_fpu_exec(struct sched_task *t);

static inline void arch_idle_wait(void)
{
    fb_console_flush();
    __asm__ volatile("sti; hlt");
}

#endif /* ARCH_AMD64_TASK_H */
