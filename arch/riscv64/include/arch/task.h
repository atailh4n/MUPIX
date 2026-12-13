#ifndef ARCH_RISCV64_TASK_H
#define ARCH_RISCV64_TASK_H

#include <stdint.h>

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
 * Trap-stack hook.  On i386 this programs TSS.esp0 so a ring-3 trap has a
 * kernel stack.  riscv64 has no user mode yet: traps from S-mode already
 * run on the kernel stack, so this is deliberately a no-op.  It becomes
 * real when user mode lands (sscratch-based stack swap).
 */
static inline void tss_set_stack(uintptr_t stack)
{
    (void)stack;
}

/* Wait for the next interrupt (used by idle loops). */
static inline void arch_idle_wait(void)
{
    asm volatile("wfi");
}

#endif /* ARCH_RISCV64_TASK_H */
