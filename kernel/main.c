#include <kernel/kernel.h>
#include <kernel/memorymgr.h>
#include <arch/keyboard.h>
#include <stdio.h>
#include <stdlib.h>

void kmain(void)
{
    kprint("Kernel loaded.", GREEN, 1);
    kprint("[KokKernel Version 0.3]", YELLOW, 1);
    kprint("Ata Ilhan Kokturk - 2023-2026", YELLOW, 1);

    // Start the shell
    shell_init();

    while (1)
    {
        char c = kbd_getchar();
        if (c != 0) {
            shell_putc(c);
        }
        arch_idle();
    }
}
