/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_ERRNO_MAP_H
#define KERNEL_ERRNO_MAP_H

/**
 * Subsystem status -> syscall-boundary errno.
 *
 * Subsystems describe failures in their own vocabulary (VFS_ERR_*,
 * FAT32_ERR_*, OBJ_ERR_*).  Those codes are internal and may gain
 * detail freely; the user-visible ABI is only the negative errno
 * returned by a syscall.  Every function here is pure:
 *
 *   - 0 maps to 0 (success),
 *   - a recognized status maps to its documented negated errno,
 *   - an unrecognized status maps to -EINVAL.
 *
 * The functions that front a subsystem which can also return a positive
 * value (a handle from IPC or shared memory) pass non-negative values
 * through unchanged.
 */

#include <kernel/errno.h>
#include <kernel/fat32.h>
#include <kernel/object.h>
#include <kernel/vfs.h>

int errno_from_vfs(int vfs_status);
int errno_from_fat32(int fat32_status);
int errno_from_object(int object_status);

/*
 * IPC and shared memory currently report only "worked" (0, or a handle
 * for create) or a single generic failure (-1); they have no per-error
 * codes yet.  Their mapping is therefore coarse: any failure becomes
 * -EINVAL and success values pass through.  Adding IPC_ERR_ or SHM_ERR_
 * codes later only changes these two functions.
 */
int errno_from_ipc(int ipc_status);
int errno_from_shmem(int shmem_status);

#endif /* KERNEL_ERRNO_MAP_H */
