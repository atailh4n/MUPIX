#include <kernel/kernel.h>
#include <kernel/memorymgr.h>
#include <kernel/tty.h>
#include <arch/keyboard.h>
#include <stdio.h>
#include <stdlib.h>

void kmain(void)
{
    tty_init();
    tty_puts("Kernel loaded.\n");
    tty_puts("[KokKernel Version 0.3]\n");
    tty_puts("Ata Ilhan Kokturk - 2023-2026\n");

    // Start the shell
    shell_init();

    while (1)
    {
        char c = tty_getc();
        if (c != 0) {
            shell_putc(c);
        }
        arch_idle();
    }
}
