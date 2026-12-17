/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_I386_TASK_H
#define ARCH_I386_TASK_H

#include <stdint.h>
#include <arch/gdt.h>
#include <kernel/fb_console.h>

/*
 * Context switch entry point (arch/i386/boot/switch.asm).
 *
 * @old_sp receives the outgoing task's saved ESP, @new_sp is the incoming
 * task's saved ESP.  The assembly pops EDI/ESI/EBX/EBP and returns, so a
 * brand-new task's stack image ends with task_bootstrap as the return
 * address.
 */
void switch_to_task(uintptr_t *old_sp, uintptr_t new_sp);

/*
 * FPU context hooks (lazy switching through CR0.TS / #NM).
 *
 *   arch_fpu_init       BSP bring-up: enable SSE for userland, sane CR0.
 *   arch_fpu_switch_out Save @out's live state if it used FP, then set TS.
 *   arch_fpu_sync       Materialise @t's live state (fork needs it even
 *                       when no switch happened since the last FP use).
 *   arch_fpu_exec       Reset @t's FP environment for a new image.
 */
struct sched_task;

void arch_fpu_init(void);
void arch_fpu_switch_out(struct sched_task *out);
void arch_fpu_sync(struct sched_task *t);
void arch_fpu_exec(struct sched_task *t);

/* Wait for the next interrupt with interrupts enabled (used by AP idle
 * loops).  i386 needs STI before HLT or a masked interrupt cannot wake it. */
static inline void arch_idle_wait(void)
{
    /*
     * Flush a pending partial line (a prompt without a newline) to the
     * framebuffer before sleeping, exactly like riscv64 does before wfi.
     */
    fb_console_flush();
    __asm__ volatile("sti; hlt");
}

#endif /* ARCH_I386_TASK_H */
