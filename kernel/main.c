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
        kprint("Kernel: init not found in MUPIXFS", RED, 1);
        while (1)
            task_yield();
    }

    void *entry_point;
    if (elf_load(elf_data, &entry_point) < 0)
    {
        kprint("Kernel: failed to load init ELF", RED, 1);
        while (1)
            task_yield();
    }
    kprint("elf enterance: ", WHITE_COLOR, 0);
    kprint_hex((uint32_t)entry_point, WHITE_COLOR);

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
    tty_puts("[MUPIX - Rooty]\n");
    kprint("[MUPIX - Rooty]", WHITE_COLOR, 1);
    kprint("Ata Ilhan Kokturk, GNUv2", WHITE_COLOR, 1);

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
