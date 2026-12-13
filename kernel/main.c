#include <kernel/console.h>
#include <arch/vga.h>
#include <arch/keyboard.h>
#include <arch/paging.h>
#include <stdio.h>
#include <stdlib.h>
#include <kernel/task.h>
#include <arch/arch_init.h>
#include <kernel/fs.h>
#include <kernel/elf.h>
#include <kernel/object.h>
#include <kernel/vfs.h>
#include <kernel/block.h>
#include <kernel/fat32.h>

/*
 * Boot mounts: the initrd at "/" and, when the first block device holds
 * a FAT32 volume, that disk at "/disk".  Exactly one line is printed per
 * mount point.  The old standalone FAT32 probe is gone: the VFS mount is
 * now the only place the boot disk is mounted, so it is never mounted
 * twice.
 */
static void boot_mounts(void)
{
    block_device_t *disk;
    int rc;

    vfs_init();

    rc = vfs_mount("/", &mupixfs_fs_type, NULL);
    if (rc == VFS_OK)
    {
        console_puts("[OK] vfs: / (mupixfs)\n");
    }
    else
    {
        console_puts("[--] vfs: /: not mounted\n");
        console_puts("[--] vfs: /disk: no mount point\n");
        return;
    }

    disk = block_first();
    if (!disk)
    {
        console_puts("[--] vfs: /disk: no disk\n");
        return;
    }

    rc = vfs_mount("/disk", &fat32_fs_type, disk);
    if (rc == VFS_OK)
        console_puts("[OK] vfs: /disk (fat32)\n");
    else
        console_puts("[--] vfs: /disk: not FAT32\n");
}

void init_wrapper()
{
    /*
     * init is a user process: give it a private address space before
     * loading.  Its first exec replaces and frees this directory.
     */
    const phys_addr_t init_dir = paging_create_user_dir();
    if (init_dir == 0)
    {
        console_puts("[ERR]: no memory for init address space"); console_putc('\n');
        while (1)
            task_yield();
    }
    task_get_current()->page_dir = init_dir;
    paging_switch(init_dir);

    size_t size;
    void *elf_data = mupixfs_load_file("init", &size);
    if (!elf_data)
    {
        console_puts("[ERR]: init not found in MUPIXFS"); console_putc('\n');
        console_put_hex((phys_addr_t)elf_data);
        while (1)
            task_yield();
    }

    void (*entry_point)(void);
    
    if (elf_load(elf_data, &entry_point) < 0)
    {
        console_puts("[ERR]: failed to load init ELF"); console_putc('\n');
        while (1)
            task_yield();
    }

    enter_user_mode(entry_point);
}

void kmain(void)
{
    console_init();

    if (object_init() != OBJ_OK)
    {
        console_puts("[ERR]: object manager init failed"); console_putc('\n');
    }
    else
    {
        console_puts("[OK] object manager init"); console_putc('\n');
    }

    boot_mounts();

    console_puts("Kernel loaded.\n");
    console_puts("[MUPIX - Microkernel, Unified, POSIX]\n");
    console_puts("Copyright (C) 2026 Ata Ilhan Kokturk\n");
    console_puts("\n");
    console_puts("This program is free software; you can redistribute it and/or modify\n");
    console_puts("it under the terms of the GNU General Public License as published by\n");
    console_puts("the Free Software Foundation; either version 2 of the License, or\n");
    console_puts("(at your option) any later version.\n");
    console_puts("\n");
    console_puts("This program is distributed in the hope that it will be useful,\n");
    console_puts("but WITHOUT ANY WARRANTY; without even the implied warranty of\n");
    console_puts("MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.\n");
    console_puts("See the GNU General Public License for more details.\n");
    console_puts("\n");

    // Spawn the init process
    task_create(init_wrapper);

    while (1)
    {
        // The kernel main loop can now just handle system-wide tasks
        // or just idle.
        // For now, let's keep it responsive to keyboard for the shell if it was still here,
        // but shell should be a user process eventually.
        arch_idle();
    }
}
