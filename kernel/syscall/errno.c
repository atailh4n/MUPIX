// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/errno_map.h>

/**
 * Pure mappings from a subsystem status to the syscall-boundary errno.
 *
 * No architecture, allocation or global state is involved, so the host
 * test (tests/test_errno.c) compiles this file directly.  See
 * kernel/include/kernel/errno_map.h for the contract.
 */

int errno_from_vfs(int vfs_status)
{
    switch (vfs_status)
    {
    case VFS_OK:              return 0;
    case VFS_ERR_INVALID:     return -EINVAL;
    case VFS_ERR_NOT_FOUND:   return -ENOENT;
    case VFS_ERR_NOT_DIR:     return -ENOTDIR;
    case VFS_ERR_IS_DIR:      return -EISDIR;
    case VFS_ERR_NO_MOUNT:    return -ENODEV;
    case VFS_ERR_EXISTS:      return -EEXIST;
    case VFS_ERR_BUSY:        return -EBUSY;
    case VFS_ERR_NO_MEMORY:   return -ENOMEM;
    case VFS_ERR_IO:          return -EIO;
    case VFS_ERR_NAME:        return -ENAMETOOLONG;
    case VFS_ERR_TOO_DEEP:    return -ELOOP;
    case VFS_ERR_READ_ONLY:   return -EROFS;
    case VFS_ERR_NOT_EMPTY:   return -ENOTEMPTY;
    case VFS_ERR_NO_SPACE:    return -ENOSPC;
    case VFS_ERR_ACCESS:      return -EACCES;
    default:                  return -EINVAL;
    }
}

int errno_from_fat32(int fat32_status)
{
    switch (fat32_status)
    {
    case FAT32_OK:              return 0;
    case FAT32_ERR_INVALID:     return -EINVAL;
    case FAT32_ERR_NOT_FAT32:   return -EIO;
    case FAT32_ERR_IO:          return -EIO;
    case FAT32_ERR_NOT_FOUND:   return -ENOENT;
    case FAT32_ERR_NOT_DIR:     return -ENOTDIR;
    case FAT32_ERR_IS_DIR:      return -EISDIR;
    case FAT32_ERR_CORRUPT:     return -EIO;
    case FAT32_ERR_CLUSTER:     return -EIO;
    case FAT32_ERR_TOO_DEEP:    return -ELOOP;
    case FAT32_ERR_NAME:        return -ENAMETOOLONG;
    case FAT32_ERR_NO_MEMORY:   return -ENOMEM;
    case FAT32_ERR_NO_SPACE:    return -ENOSPC;
    case FAT32_ERR_EXISTS:      return -EEXIST;
    default:                    return -EINVAL;
    }
}

int errno_from_object(int object_status)
{
    switch (object_status)
    {
    case OBJ_OK:              return 0;
    case OBJ_ERR_INVALID:     return -EINVAL;
    case OBJ_ERR_NOT_FOUND:   return -ENOENT;
    case OBJ_ERR_ACCESS:      return -EACCES;
    case OBJ_ERR_EXISTS:      return -EEXIST;
    case OBJ_ERR_NO_MEMORY:   return -ENOMEM;
    case OBJ_ERR_HANDLE:      return -EBADF;
    case OBJ_ERR_TOO_DEEP:    return -ELOOP;
    default:                  return -EINVAL;
    }
}

int errno_from_ipc(int ipc_status)
{
    /* 0 or a handle is success; there is exactly one failure value. */
    return ipc_status >= 0 ? ipc_status : -EINVAL;
}

int errno_from_shmem(int shmem_status)
{
    /* 0 or a handle is success; there is exactly one failure value. */
    return shmem_status >= 0 ? shmem_status : -EINVAL;
}
