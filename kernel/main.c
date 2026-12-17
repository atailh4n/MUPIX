// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/boot.h>
#include <kernel/console.h>
#include <kernel/dag_run.h>
#include <kernel/device.h>
#include <kernel/display.h>
#include <kernel/fat32.h>
#include <kernel/fat32_vfs.h>
#include <kernel/fs.h>
#include <kernel/mupixfs_vfs.h>
#include <kernel/object.h>
#include <kernel/partition.h>
#include <kernel/service.h>
#include <kernel/time.h>
#include <kernel/version.h>
#include <kernel/vfs.h>
#include <arch/task.h>

/* The window over the boot disk's FAT32 partition; it outlives the mount. */
static partition_subdev_t disk_subdev;

/*
 * Decimal 64-bit LBA without 64-bit division (i386 has no __udivdi3 in the
 * kernel): values above 4 GiB print as the high half followed by the low
 * half zero-padded to ten digits.
 */
static void put_dec64(uint64_t value)
{
    char buf[10];
    int i = 0;

    if (value > 0xFFFFFFFFu)
    {
        uint32_t lo = (uint32_t)value;

        console_putdec((uint32_t)(value >> 32));
        for (int d = 9; d >= 0; d--)
        {
            buf[d] = (char)('0' + lo % 10);
            lo /= 10;
        }
        for (int d = 0; d < 10; d++)
            console_putc(buf[d]);
        return;
    }

    {
        uint32_t v = (uint32_t)value;

        if (v == 0)
        {
            console_putc('0');
            return;
        }
        while (v)
        {
            buf[i++] = (char)('0' + v % 10);
            v /= 10;
        }
        while (i > 0)
            console_putc(buf[--i]);
    }
}

/* "MBR partition 1 at LBA 2048" / "GPT partition 2 (data) at LBA ..." */
static void print_partition_name(const partition_t *part, size_t index)
{
    if (part->is_gpt)
    {
        console_puts("GPT partition ");
        console_putdec((uint32_t)(index + 1));
        if (part->label[0])
        {
            console_puts(" (");
            console_puts(part->label);
            console_putc(')');
        }
    }
    else
    {
        console_puts("MBR partition ");
        console_putdec((uint32_t)(index + 1));
    }
    console_puts(" at LBA ");
    put_dec64(part->start_lba);
}

/*
 * Mount /disk from the boot disk.
 *
 * A FAT BPB at LBA 0 keeps the old whole-disk (superfloppy) behaviour.
 * Otherwise the partition table is scanned and the first FAT32 partition is
 * mounted through a sub-device that presents it at sector 0, so the FAT32
 * driver never learns about partitions.
 *
 * Returns non-zero when /disk was mounted.
 */
static int boot_mount_disk(block_device_t *dev)
{
    partition_t parts[PARTITION_MAX];
    size_t count = 0;
    int rc;

    if (partition_bpb_at(dev, 0))
    {
        rc = vfs_mount("/disk", &fat32_fs_type, dev);
        if (rc == VFS_OK)
        {
            console_puts("[OK] vfs: /disk (fat32)\n");
            return 1;
        }
        console_puts("[--] vfs: /disk: not FAT32\n");
        return 0;
    }

    rc = partition_scan(dev, parts, PARTITION_MAX, &count);
    if (rc != PARTITION_OK)
    {
        console_puts("[--] vfs: /disk: unreadable partition table\n");
        return 0;
    }

    for (size_t i = 0; i < count; i++)
    {
        const bool bpb = partition_bpb_at(dev, parts[i].start_lba);
        int mount_rc = -1;

        /* A FAT type hint or a BPB at the start makes it a candidate. */
        if (!bpb && !partition_type_is_fat(parts[i].type))
            continue;

        if (bpb && partition_subdev_init(&disk_subdev, dev, &parts[i]) ==
                        PARTITION_OK)
            mount_rc = vfs_mount("/disk", &fat32_fs_type,
                                 &disk_subdev.block);

        if (mount_rc == VFS_OK)
        {
            console_puts("[OK] vfs: /disk (fat32, ");
            print_partition_name(&parts[i], i);
            console_puts(")\n");
            return 1;
        }

        console_puts("[--] vfs: /disk: ");
        print_partition_name(&parts[i], i);
        console_puts(bpb ? ": not FAT32\n" : ": no FAT BPB\n");
    }

    console_puts("[--] vfs: /disk: no FAT32 partition\n");
    return 0;
}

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

    return boot_mount_disk(info->disk);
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
     * Create /services, the name space servers publish their endpoints in
     * (object_publish/service_open).  Needs the object manager and runs
     * before any user task could ask for a service.
     */
    if (service_init() != 0)
    {
        console_puts("[ERR]: service namespace init failed"); console_putc('\n');
    }

    /*
     * Publish the hardware windows the arch drivers registered during their
     * probe as /devices/<name> capabilities.  Needs the object manager and
     * runs before any server could ask for one.
     */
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
    if (info->initrd)
        mupixfs_init((void *)info->initrd);

    const int disk_mounted = boot_mounts(info);

    vfs_boot_self_test(disk_mounted);

    console_puts("Kernel loaded.\n");
    console_puts("[MUPIX " MUPIX_VERSION_FULL
                 " - capability-based hybrid kernel, ring-3 services]\n");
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
