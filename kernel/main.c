#include <kernel/kernel.h>
#include <kernel/malloc.h>
#include <kernel/tty.h>
#include <arch/vga.h>
#include <arch/keyboard.h>
#include <stdio.h>
#include <stdlib.h>
#include <kernel/task.h>
#include <kernel/fs.h>
#include <kernel/elf.h>

void init_wrapper()
{
    size_t size;
    void *elf_data = mupixfs_load_file("init", &size);
    if (!elf_data)
    {
        kprint("[ERR]: init not found in MUPIXFS", RED, 1);
        while (1)
            task_yield();
    }

    void *entry_point;
    if (elf_load(elf_data, &entry_point) < 0)
    {
        kprint("[ERR]: failed to load init ELF", RED, 1);
        while (1)
            task_yield();
    }

    enter_user_mode((void (*)(void))entry_point);
}

/**
 * shell_wrapper - Kernel task to run the interactive shell
 * 
 * This task polls the keyboard and feeds characters to the shell subsystem.
 * It allows the shell to run concurrently with the init process.
 */
void shell_wrapper()
{
    extern void shell_init(void);
    extern void shell_putc(char c);
    extern char kbd_getchar(void);

    shell_init();
    while (1)
    {
        char c = kbd_getchar();
        if (c != 0)
        {
            shell_putc(c);
        }
        task_yield();
    }
}

void kmain(void)
{
    tty_init();
    tty_puts("Kernel loaded.\n");
    tty_puts("[MUPIX - Microkernel, Unified, POSIX]\n");
    kprint("[MUPIX - Microkernel, Unified, POSIX]", WHITE_COLOR, 1);

    tty_puts("Copyright (C) 2026 Ata Ilhan Kokturk\n");
    tty_puts("\n");
    tty_puts("This program is free software; you can redistribute it and/or modify\n");
    tty_puts("it under the terms of the GNU General Public License as published by\n");
    tty_puts("the Free Software Foundation; either version 2 of the License, or\n");
    tty_puts("(at your option) any later version.\n");
    tty_puts("\n");
    tty_puts("This program is distributed in the hope that it will be useful,\n");
    tty_puts("but WITHOUT ANY WARRANTY; without even the implied warranty of\n");
    tty_puts("MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.\n");
    tty_puts("See the GNU General Public License for more details.\n");
    tty_puts("\n");

    kprint("Copyright (C) 2026 Ata Ilhan Kokturk", LIGHT_GRAY, 1);
    kprint("", BLACK, 1);

    kprint("This program is free software; you can redistribute it and/or modify", LIGHT_GRAY, 1);
    kprint("it under the terms of the GNU General Public License as published by", LIGHT_GRAY, 1);
    kprint("the Free Software Foundation; either version 2 of the License, or", LIGHT_GRAY, 1);
    kprint("(at your option) any later version.", LIGHT_GRAY, 1);

    kprint("", BLACK, 1);

    kprint("This program is distributed in the hope that it will be useful,", LIGHT_GRAY, 1);
    kprint("but WITHOUT ANY WARRANTY; without even the implied warranty of", LIGHT_GRAY, 1);
    kprint("MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.", LIGHT_GRAY, 1);
    kprint("See the GNU General Public License for more details.", LIGHT_GRAY, 1);

    kprint("", BLACK, 1);

    // Spawn the init process
    task_create(init_wrapper);
    
    // Spawn the shell task
    task_create(shell_wrapper);

    while (1)
    {
        // The kernel main loop can now just handle system-wide tasks
        // or just idle.
        // For now, let's keep it responsive to keyboard for the shell if it was still here,
        // but shell should be a user process eventually.
        arch_idle();
    }
}
