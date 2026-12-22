// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdint.h>

#include <arch/acpi.h>
#include <arch/console.h>
#include <arch/idt.h>
#include <arch/vga.h>

#include <kernel/console.h>
#include <kernel/errno.h>
#include <kernel/sched.h>
#include <kernel/syscall.h>
#include <kernel/task.h>
#include <arch/tls.h>

/*
 * i386 syscall glue.
 *
 * syscall_entry.asm saves a struct regs on the kernel stack and calls
 * syscall_handler(r).  This file only translates that frame into the
 * generic convention and implements the platform hooks; every syscall
 * implementation lives in kernel/syscall/syscall.c.
 *
 * Argument order (the generic args[6] array):
 *
 *   args[0] = ebx
 *   args[1] = ecx
 *   args[2] = edx
 *   args[3] = esi
 *   args[4] = edi
 *   args[5] = ebp
 *
 * The syscall number is eax and the result is written back to eax, which
 * syscall_entry.asm restores through popad.
 */

void syscall_handler(struct regs *r)
{
    uintptr_t args[6] = {
        r->ebx, r->ecx, r->edx, r->esi, r->edi, r->ebp,
    };

    /*
     * fork() and clone() need the parent's saved user frame (eip/esp/
     * eflags and the general registers), which is not part of the
     * six-argument ABI.  The current task descriptor carries a user_regs
     * slot used by task_bootstrap when a forked child first runs; publish
     * the frame there for the duration of those calls and restore it
     * afterwards.
     *
     * Only for fork/clone: a non-returning syscall (exit, execve, a
     * fault) would leave a pointer into this kernel stack behind in the
     * field, and the reaper later kfree()s user_regs.  Interrupts are
     * disabled in this gate (0xEE), and the slot is per-thread, so no
     * other CPU can observe it.
     */
    sched_task_t *current = sched_get_current();
    struct regs *saved_regs = current ? current->user_regs : NULL;
    const int published =
        current && (r->eax == SYS_FORK || r->eax == SYS_CLONE ||
                    r->eax == SYS_SIGRETURN);

    if (published)
        current->user_regs = r;

    /*
     * Re-enable interrupts during syscall execution so SMP TLB shootdown
     * IPIs, timer ticks, and cross-CPU exit_group() preemption are never
     * blocked for the duration of a syscall.
     */
    asm volatile("sti");
    const intptr_t result = syscall_dispatch(r->eax, args);
    asm volatile("cli");

    if (published)
        current->user_regs = saved_regs;

    r->eax = (uint32_t)result;

    /*
     * A sibling called exit_group(): this thread was asked to die at a
     * safe point.  The syscall has returned, so no lock is held; exit for
     * good.  Never returns.
     */
    if (current && current->exit_requested)
        task_exit(current->proc->exit_status);
}

/* ---- platform hooks ---- */

void arch_syscall_clear_console(void)
{
    vga_clear_screen();
}

int arch_power(uint32_t mode)
{
    if (mode == POWER_MODE_RESET)
    {
        acpi_reboot();
        /* acpi_reboot() triple-faults as its last resort: unreachable. */
        return -ENODEV;
    }
    if (mode == POWER_MODE_OFF)
    {
        acpi_shutdown();
        /*
         * acpi_shutdown() parks once \_S5 was written; returning means the
         * firmware had no usable S5 path.
         */
        return -ENODEV;
    }
    return -EINVAL;
}

int arch_syscall_getchar(void)
{
    /* Serial first, then the keyboard ring; 0 means "nothing yet". */
    return (int)(unsigned char)console_getc();
}

/*
 * set_thread_area / get_thread_area (i386): the per-process LDT and the
 * %gs TLS entries are managed in arch/i386/kernel/tls.c.
 */
int arch_syscall_set_thread_area(uintptr_t u_info)
{
    return arch_set_thread_area(u_info);
}

int arch_syscall_get_thread_area(uintptr_t u_info)
{
    return arch_get_thread_area(u_info);
}
