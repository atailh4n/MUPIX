/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_RISCV64_TASK_H
#define ARCH_RISCV64_TASK_H

#include <stdint.h>
#include <kernel/fb_console.h>

/*
 * Context switch entry point (arch/riscv64/kernel/switch.S).
 *
 * @old_sp receives the outgoing task's saved SP, @new_sp is the incoming
 * task's saved SP.  Callee-saved registers (ra, sp, s0-s11) are saved on
 * the old stack and restored from the new one; a brand-new task's stack
 * image ends with task_bootstrap as the saved ra.
 */
void switch_to_task(uintptr_t *old_sp, uintptr_t new_sp);

/*
 * FPU context hooks.
 *
 * riscv64 saves/restores lazily through sstatus.FS at the U-mode trap
 * boundary (arch/riscv64/kernel/trap.c), not at the context switch, so
 * arch_fpu_switch_out() is a no-op here.  arch_fpu_sync() is too: a
 * U-mode task's FP state was already saved when it trapped into the
 * kernel, which is the only way it can reach fork.
 */
struct sched_task;

void arch_fpu_init(void);
void arch_fpu_switch_out(struct sched_task *out);
void arch_fpu_sync(struct sched_task *t);
void arch_fpu_exec(struct sched_task *t);

/*
 * Trap-stack hook.  On i386 this programs TSS.esp0 so a ring-3 trap has a
 * kernel stack.  riscv64 does not need it here: sscratch is loaded with
 * the kernel stack pointer by arch_enter_user() and by the trap return
 * path exactly when control leaves for U-mode, and is zero while in
 * S-mode (see the invariant in trap_entry.S).  Writing it on every
 * scheduler switch would break traps taken from S-mode tasks.
 */
static inline void tss_set_stack(uintptr_t stack)
{
    (void)stack;
}

/* Wait for the next interrupt (used by idle loops). */
static inline void arch_idle_wait(void)
{
    /*
     * Before sleeping, push any pending partial line to a virtual display
     * (virtio-gpu): complete lines flush on their own, but a prompt has no
     * trailing newline.  A no-op when the framebuffer console is inactive
     * or has no flush hook.
     */
    fb_console_flush();
    asm volatile("wfi");
}

#endif /* ARCH_RISCV64_TASK_H */
