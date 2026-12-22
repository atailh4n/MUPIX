// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef _KERNEL_FS_H
#define _KERNEL_FS_H

#include <stdint.h>
#include <stddef.h>

#define MUPIXFS_MAGIC "MFF1"
#define MUPIXFS_MAX_FILENAME 64

struct mupixfs_header
{
    char magic[4];
    uint32_t num_files;
    uint32_t image_size;
} __attribute__((packed));

struct mupixfs_entry
{
    char name[MUPIXFS_MAX_FILENAME];
    uint32_t offset;
    uint32_t size;
} __attribute__((packed));

void mupixfs_init(void *mmap_addr, size_t mapped_size);
void *mupixfs_load_file(const char *name, size_t *size);

/*
 * Boot VFS self-test (kernel/fs/boot_selftest.c).  Checks the initrd
 * mounted at "/".  Missing optional initrd data files are skipped, not
 * treated as failures.  External disks are mounted by userspace (fssrv).
 */
void vfs_boot_self_test(void);

#endif
