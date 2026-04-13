#include <kernel/kernel.h>
#include <kernel/memorymgr.h>
#include <kernel/task.h>
#include <arch/keyboard.h>
#include <stdio.h>
#include <stdlib.h>

void kmain(void)
{
    kprint("Kernel loaded.", GREEN, 1);
    kprint("[KokKernel Version 0.3]", YELLOW, 1);
    kprint("Ata Ilhan Kokturk - 2023-2026", YELLOW, 1);
    
    // Initialize multitasking
    task_init();

    // Start the shell
    shell_init();

    while(1) {
        if (kbd_has_char()) {
            char c = kbd_getchar();
            shell_putc(c);
        }
        arch_idle();
    }
}
