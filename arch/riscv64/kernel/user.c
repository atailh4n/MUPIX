// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdint.h>
#include <stddef.h>
#include <arch/console.h>
#include <arch/user.h>
#include <kernel/sched.h>

/*
 * riscv64 user-mode support.
 *
 * U-mode entry lives in trap_entry.S (arch_enter_user and
 * arch_resume_user_frame); this file only handles a trap from U-mode
 * that the kernel cannot return from.  A fault kills exactly that task:
 * it is marked a zombie and the scheduler runs the next ready task, so
 * the shell survives a crashing child.
 */

void user_task_abort(uint64_t cause, uint64_t sepc, uint64_t stval)
{
    sched_task_t *cur = sched_get_current();

    console_puts("[user] fault cause ");
    console_putdec64(cause);
    console_puts(" sepc ");
    console_puthex(sepc);
    console_puts(" stval ");
    console_puthex(stval);
    console_puts(" pid ");
    console_putdec64(cur ? cur->pid : 0);
    console_puts(" tick ");
    console_putdec64(sched_get_ticks());
    console_puts(", killing task\n");

    sched_exit(-1);

    for (;;)
        asm volatile("wfi");
}
