// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdint.h>

#include <arch/sbi.h>

#include <kernel/console.h>
#include <kernel/errno.h>
#include <kernel/syscall.h>

/*
 * riscv64 syscall platform hooks.
 *
 * The trap glue (arch/riscv64/kernel/trap.c) translates the ecall frame
 * into the generic convention; the syscall implementations themselves
 * live in kernel/syscall/syscall.c.
 */

void arch_syscall_clear_console(void)
{
    /*
     * The SBI debug console is a raw byte sink with no clear operation.
     * Emitting ANSI escapes would depend on the terminal, so this is a
     * documented no-op (the syscall still succeeds).
     */
}

int arch_power(uint32_t mode)
{
    struct sbi_ret ret;

    if (mode == POWER_MODE_OFF)
    {
        /* SRST shutdown with the legacy fallback, then park (never returns). */
        sbi_shutdown();
        return -ENODEV;
    }
    if (mode == POWER_MODE_RESET)
    {
        ret = sbi_call(SBI_EXT_SRST, 0, SBI_SRST_TYPE_COLD_REBOOT,
                       0, 0, 0, 0, 0);
        if (ret.error != 0)
            ret = sbi_call(SBI_EXT_SRST, 0, SBI_SRST_TYPE_WARM_REBOOT,
                           0, 0, 0, 0, 0);
        if (ret.error != 0)
            return -ENODEV;
        /* SRST accepted the reset but the platform ignored it: park. */
        for (;;)
            asm volatile("wfi");
    }
    return -EINVAL;
}

int arch_syscall_getchar(void)
{
    /*
     * One byte from the console input path, which polls every source:
     * virtio-input first (when the driver is up), then the SBI legacy
     * console.  OpenSBI's getchar is non-blocking and returns -1 when the
     * UART has nothing pending; arch_console_getc() maps that to 0, the
     * generic "nothing yet" the read syscall yields and retries on.
     */
    return (int)(unsigned char)console_getc();
}

/*
 * Thread-local storage descriptors: riscv64 keeps its thread pointer in
 * tp (user-owned) and has no LDT, so the i386 calls do not exist.
 */
int arch_syscall_set_thread_area(uintptr_t u_info)
{
    (void)u_info;
    return -38; /* -ENOSYS */
}

int arch_syscall_get_thread_area(uintptr_t u_info)
{
    (void)u_info;
    return -38; /* -ENOSYS */
}
