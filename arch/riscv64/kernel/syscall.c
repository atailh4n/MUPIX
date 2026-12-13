#include <stdint.h>

#include <arch/sbi.h>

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

void arch_syscall_reboot(void)
{
    struct sbi_ret ret =
        sbi_call(SBI_EXT_SRST, 0, SBI_SRST_TYPE_COLD_REBOOT, 0, 0, 0, 0, 0);

    if (ret.error != 0)
        sbi_call(SBI_EXT_SRST, 0, SBI_SRST_TYPE_WARM_REBOOT, 0, 0, 0, 0, 0);

    /* A platform that ignores SRST must not fall back into the kernel. */
    for (;;)
        asm volatile("wfi");
}

void arch_syscall_shutdown(void)
{
    /* SRST shutdown with the legacy fallback, then park (never returns). */
    sbi_shutdown();
}

int arch_syscall_getchar(void)
{
    /*
     * No input driver exists in the riscv64 bring-up: SBI's modern DBCN
     * extension has no read function and the legacy getchar is not
     * provided either.  Report "no input source" so the read syscall
     * fails immediately instead of yielding forever.
     */
    return -1;
}
