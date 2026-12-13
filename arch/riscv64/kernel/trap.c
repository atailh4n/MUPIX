#include <stdint.h>
#include <arch/console.h>
#include <arch/sbi.h>

extern void trap_entry(void);
extern uint64_t boot_hartid;

void trap_init(void)
{
    unsigned long addr = (unsigned long)trap_entry;

    /* Direct mode: the low two bits of stvec are zero. */
    asm volatile("csrw stvec, %0" : : "r"(addr) : "memory");
}

/*
 * Called from trap_entry with the four CSRs OpenSBI forwards to S-mode.
 * Never returns.
 */
void trap_handler(uint64_t scause, uint64_t sepc, uint64_t stval,
                  uint64_t sstatus)
{
    console_puts("\n[trap] hart ");
    console_putdec(boot_hartid);
    console_putc('\n');

    console_puts("[trap] scause  = ");
    console_puthex(scause);
    if (scause == 3)
        console_puts(" (breakpoint)");
    console_putc('\n');

    console_puts("[trap] sepc    = ");
    console_puthex(sepc);
    console_putc('\n');

    console_puts("[trap] stval   = ");
    console_puthex(stval);
    console_putc('\n');

    console_puts("[trap] sstatus = ");
    console_puthex(sstatus);
    console_putc('\n');

    console_puts("[trap] shutting down through SBI\n");
    sbi_shutdown();

    for (;;)
        asm volatile("wfi");
}
