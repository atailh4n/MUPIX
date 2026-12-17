// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/panic.h>
#include <kernel/console.h>
#include <arch/sbi.h>

/*
 * riscv64 halt path.  OpenSBI owns the console and the power-off path, so
 * a panic prints through the console and asks SBI to shut the machine
 * down (QEMU then exits successfully, which is what the boot tests want).
 */

void arch_panic_prepare(void)
{
    asm volatile("csrci sstatus, 2" ::: "memory");
}

void arch_panic_halt(const char *msg)
{
    console_puts("[panic] ");
    console_puts(msg ? msg : "halt");
    console_puts("\n[panic] shutting down through SBI\n");

    sbi_shutdown();

    for (;;)
        asm volatile("wfi");
}
