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
     * Console input comes from the SBI legacy console extension (there is
     * no modern DBCN read function).  OpenSBI's getchar is non-blocking
     * and returns -1 when the UART has nothing pending; the generic
     * contract is 0 for "nothing yet", so the read syscall yields and
     * retries instead of treating it as an error.
     */
    int c = sbi_console_getchar();

    return c < 0 ? 0 : c;
}
