// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/boot.h>
#include <kernel/bootargs.h>
#include <kernel/config.h>
#include <kernel/console.h>
#include <kernel/devfs.h>
#if CONFIG_DAG_DEMO
#include <kernel/dag_run.h>
#endif
#include <kernel/device.h>
#include <kernel/display.h>
#include <kernel/fs.h>
#include <kernel/mupixfs_vfs.h>
#include <kernel/object.h>
#include <kernel/panic.h>
#include <kernel/pci.h>
#include <kernel/task.h>
#include <kernel/time.h>
#include <kernel/version.h>
#include <kernel/vfs.h>
#include <arch/task.h>
#include <mupix_ids.h>

/*
 * PID 1 argv, built once from the boot command line (plan 0.10-03 B3).
 * The storage is static because arch_enter_init() runs later in another
 * task; the parsed bootargs_t itself is a local of kernel_main() and is
 * never reachable after this.
 */
static char g_init_argv_storage[BOOTARGS_ARGV_MAX];
static char *g_init_argv[BOOTARGS_MAX_TOKENS + 2] = { (char *)BOOT_INIT_PATH };
static int g_init_argc = 1;

/* PID 1's argv and its count, for the architecture init entry. */
char *const *boot_init_argv(int *argc)
{
    if (argc)
        *argc = g_init_argc;
    return g_init_argv;
}

/*
 * Parse the raw command line into the fixed-size table and turn it into
 * PID 1's argv.  The kernel interprets no key (plan B2): everything the
 * parser accepted reaches init in its original order.
 */
static void boot_init_argv_build(const boot_info_t *info)
{
    bootargs_t args;

    bootargs_reset(&args);
    bootargs_parse(&args, info->cmdline, info->cmdline_len);

    const int argc = bootargs_build_argv(
        &args, BOOT_INIT_PATH, g_init_argv_storage, sizeof(g_init_argv_storage),
        g_init_argv, (int)(sizeof(g_init_argv) / sizeof(g_init_argv[0])));

    if (argc < 0)
    {
        /* Unreachable: the parser bounds the text below the storage size. */
        g_init_argv[0] = (char *)BOOT_INIT_PATH;
        g_init_argv[1] = NULL;
        g_init_argc = 1;
        return;
    }
    g_init_argc = argc;
}

/*
 * Boot mounts: only the read-only initrd at "/".  External disks, partition
 * tables, filesystems, and mount points are selected and owned by userspace
 * (blksrv/drv_* + fssrv).
 */
static void boot_mounts(void)
{
    /*
     * The initrd stores no metadata: the mount record supplies the
     * security descriptor of every inode.  Boot content is executable and
     * searchable but never writable (0555 files, 0755 directories), owned
     * by the boot identity, no MS_* restriction.  Policy files are
     * tightened to 0444 by init after its ownership check.
     */
    const mount_sec_t root_sec = { 0u, 0u, 0555u, 0755u, 0u };

    vfs_init();

    if (vfs_mount_ex("/", &mupixfs_fs_type, NULL, &root_sec) == VFS_OK)
        console_puts("[OK] vfs: / (mupixfs)\n");
    else
        console_puts("[--] vfs: /: not mounted\n");

    /*
     * /dev is a kernel mount created before PID 1 exists (plan V6):
     * built-in device nodes plus the namespace services register into.
     * The mount point need not exist in the read-only initrd; mount
     * traversal resolves the mount before the parent filesystem is asked
     * for the component.  The directory is sticky, owned by the boot
     * identity with the terminal class group (the plan's devreg group is
     * the current class-gid table's tty).
     */
    if (devfs_mount("/dev", 0u, MUPIX_GID_TTY, 01775u, 0u) == 0)
        console_puts("[OK] vfs: /dev (devfs)\n");
    else
        console_puts("[--] vfs: /dev: not mounted\n");

    /*
     * /usr is the read-only system tree (plan V7/V8): the initrd's usr
     * subtree mounted at /usr with MS_RDONLY|MS_NOSUID.  A later boot
     * stage may mount the disk tree over it; the top mount's flags win.
     * (The plan describes this as a self bind mount; mounting the
     * subtree directly is the same view without requiring /usr to exist
     * as an initrd entry first.)
     */
    {
        const mount_sec_t usr_sec = { 0u, 0u, 0555u, 0755u,
                                      MS_RDONLY | MS_NOSUID };

        if (vfs_mount_full("/usr", &mupixfs_fs_type, (void *)"usr", &usr_sec,
                           "initrd:/usr") == VFS_OK)
            console_puts("[OK] vfs: /usr (initrd, ro nosuid)\n");
        else
            console_puts("[--] vfs: /usr: not mounted\n");
    }

    /*
     * Reserve the root-selection mount point.  The initrd is read-only, so
     * on that root the directory cannot be created; a mount point may be
     * absent, and the mount at the path still resolves.  Task 03's init
     * mounts the selected root here and calls root_switch("/.newroot").
     */
    if (vfs_prepare_mount_point("/.newroot", 0755u) == VFS_OK)
        console_puts("[OK] vfs: /.newroot mount point\n");
    else
        console_puts("[--] vfs: /.newroot mount point unavailable\n");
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
     * Register all remaining PCI endpoints (e.g. secondary virtio-blk-pci,
     * NVMe, xHCI) generically into the Device Manager without needing per-
     * driver calls in arch_init.c, then publish /devices/<name>.
     */
    pci_register_devices();
    device_init();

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
    mupixfs_init((void *)info->initrd, info->initrd_size);
    if (!mupixfs_load_file(BOOT_INIT_FILE, NULL))
        panic("missing or invalid boot image: expected " BOOT_INIT_PATH);

    boot_mounts();

    vfs_boot_self_test();

    console_puts("Kernel loaded.\n");
    console_puts("[MUPIX " MUPIX_VERSION_FULL
                 " - capability-based hybrid kernel]\n");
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

    /*
     * Turn the raw bootloader command line into PID 1's argv before the
     * first user process exists.  It is delivered as argv only (plan B3):
     * no global table, file or environment variable keeps a copy.
     */
    boot_init_argv_build(info);

    /* Earlier kernel workers use dynamic IDs. The first user process
     * always owns PID 1, even before another CPU can run it. */
    arch_create_task(SCHED_INIT_PID, arch_enter_init);

    /*
     * Idle loop.  It runs whenever the user tasks are preempted, blocked
     * or waiting for console input; shutdown is requested from userland.
     */
    for (;;)
        arch_idle_wait();
}
