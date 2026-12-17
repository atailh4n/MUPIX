/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_FAT32_VFS_H
#define KERNEL_FAT32_VFS_H

#include <kernel/vfs.h>

/*
 * VFS adapter for FAT32 (kernel/fs/fat32_vfs.c).  Kept apart from
 * fat32.h so the on-disk core stays free of VFS types.
 */
extern const vfs_fs_type_t fat32_fs_type;

#endif /* KERNEL_FAT32_VFS_H */
