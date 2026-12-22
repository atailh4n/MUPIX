// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include "kernel/panic.h"
#include <kernel/console.h>
#include <kernel/klog.h>
#include <stdint.h>

/*
 * Stack-protector runtime (kernel link unit).
 *
 * The guard is seeded from a timestamp early in the architecture boot
 * path (arch_init on i386, after the rdtime probe on riscv64).  Until
 * then it is zero, which makes early canaries inert; see
 * kernel/include/kernel/stack_chk.h.  The userland provides its own
 * guard and __stack_chk_fail in libc/src/stack_chk.c, which is never
 * part of the kernel object list.
 */
uintptr_t __stack_chk_guard;

__attribute__((noreturn, no_stack_protector))
void __stack_chk_fail(void)
{
    panic("stack smashing detected");
    __builtin_unreachable();
}

/**
 * panic - Unrecoverable kernel error
 * @msg: Error message
 *
 * Arch-independent part: stop the world, print through the console, then
 * let the architecture halt.  The arch hook owns the platform-specific
 * last-resort output so this file never mentions VGA, SBI or a CPU.
 */
void panic(const char *msg)
{
    arch_panic_prepare();

    /*
     * Record the panic if the ring lock is free, and in every case stop
     * console capture before printing: the console path feeds the ring,
     * and a wedged CPU may still own its lock.
     */
    klog_emit_panic(LOG_SEV_FATAL, 0, 0, "kernel", "KERNEL PANIC: %s",
                    msg ? msg : "halt");

    console_puts("\n*** KERNEL PANIC: ");
    console_puts(msg);
    console_puts(" ***\n");

    arch_panic_halt(msg);
}
