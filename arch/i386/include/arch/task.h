#ifndef ARCH_I386_TASK_H
#define ARCH_I386_TASK_H

#include <stdint.h>
#include <arch/gdt.h>

/*
 * Context switch entry point (arch/i386/boot/switch.asm).
 *
 * @old_sp receives the outgoing task's saved ESP, @new_sp is the incoming
 * task's saved ESP.  The assembly pops EDI/ESI/EBX/EBP and returns, so a
 * brand-new task's stack image ends with task_bootstrap as the return
 * address.
 */
void switch_to_task(uintptr_t *old_sp, uintptr_t new_sp);

/* Wait for the next interrupt with interrupts enabled (used by AP idle
 * loops).  i386 needs STI before HLT or a masked interrupt cannot wake it. */
static inline void arch_idle_wait(void)
{
    __asm__ volatile("sti; hlt");
}

#endif /* ARCH_I386_TASK_H */
