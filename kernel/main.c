#include <kernel/boot.h>
#include <kernel/console.h>
#include <kernel/dag_run.h>
#include <kernel/display.h>
#include <kernel/fat32.h>
#include <kernel/fat32_vfs.h>
#include <kernel/fs.h>
#include <kernel/mupixfs_vfs.h>
#include <kernel/object.h>
#include <kernel/time.h>
#include <kernel/vfs.h>
#include <arch/task.h>

/*
 * Boot mounts: the initrd at "/" and, when a block device is present, the
 * FAT32 volume at "/disk".  Exactly one line is printed per mount point.
 * The VFS mount is the only place the boot disk is mounted, so it is
 * never mounted twice.
 *
 * Returns non-zero when /disk was mounted (the VFS self-test reads the
 * disk file only in that case).
 */
static int boot_mounts(const boot_info_t *info)
{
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
        return 0;
    }

    if (!info->disk)
    {
        console_puts("[--] vfs: /disk: no disk\n");
        return 0;
    }

    rc = vfs_mount("/disk", &fat32_fs_type, info->disk);
    if (rc == VFS_OK)
    {
        console_puts("[OK] vfs: /disk (fat32)\n");
        return 1;
    }

    console_puts("[--] vfs: /disk: not FAT32\n");
    return 0;
}

void kernel_main(const boot_info_t *info)
{
    if (object_init() != OBJ_OK)
    {
        console_puts("[ERR]: object manager init failed"); console_putc('\n');
    }
    else
    {
        console_puts("[OK] object manager init"); console_putc('\n');
    }

    /*
     * Anchor the wall clock once, before any user task can ask for it.
     * The monotonic clock is the scheduler tick (already running on both
     * arches at this point).
     */
    time_init();

    /*
     * The display object wraps the framebuffer, which the architecture has
     * already brought up (virtio-gpu on riscv64, Multiboot fb on i386) or
     * reported as absent.  init gets the capability right before it runs.
     */
    display_init();

    /* The image is immutable after boot; the VFS adapter reads it directly. */
    if (info->initrd)
        mupixfs_init((void *)info->initrd);

    const int disk_mounted = boot_mounts(info);

    vfs_boot_self_test(disk_mounted);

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

    /*
     * Dependency-aware scheduling demo (kernel/dag/dag_run.c).  It is a
     * development demonstration, not a boot step, so it is off by
     * default: `make ENABLE_DAG_DEMO=1`.
     */
#if CONFIG_DAG_DEMO
    dag_demo();
#endif

    /* Architecture-specific: create or exec the first user process. */
    arch_start_init();

    /*
     * Idle loop.  It runs whenever the user tasks are preempted, blocked
     * or waiting for console input; shutdown is requested from userland.
     */
    for (;;)
        arch_idle_wait();
}
