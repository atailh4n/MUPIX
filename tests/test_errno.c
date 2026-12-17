// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side tests for the syscall-boundary errno mappings.
 *
 * This suite compiles the REAL kernel/syscall/errno.c (see
 * scripts/run_tests.sh).  The mappings are pure functions with no
 * architecture, allocation or global state, so nothing has to be
 * stubbed.  Every subsystem status is checked against its exact errno,
 * and the documented fallback for unknown values is pinned down too.
 */

#include <kernel/errno_map.h>

#include <stdio.h>

static int tests_passed = 0;
static int tests_failed = 0;

#define TEST_ASSERT(cond, msg) \
    do { \
        if (cond) { \
            printf("  PASS: %s\n", msg); \
            tests_passed++; \
        } else { \
            printf("  FAIL: %s\n", msg); \
            tests_failed++; \
        } \
    } while (0)

#define EXPECT(fn, code, want) \
    TEST_ASSERT(fn(code) == (want), #fn "(" #code ") == " #want)

int main(void)
{
    printf("errno mappings\n");
    printf("--------------\n");

    /* VFS statuses (kernel/include/kernel/vfs.h). */
    EXPECT(errno_from_vfs, VFS_OK, 0);
    EXPECT(errno_from_vfs, VFS_ERR_INVALID, -EINVAL);
    EXPECT(errno_from_vfs, VFS_ERR_NOT_FOUND, -ENOENT);
    EXPECT(errno_from_vfs, VFS_ERR_NOT_DIR, -ENOTDIR);
    EXPECT(errno_from_vfs, VFS_ERR_IS_DIR, -EISDIR);
    EXPECT(errno_from_vfs, VFS_ERR_NO_MOUNT, -ENODEV);
    EXPECT(errno_from_vfs, VFS_ERR_EXISTS, -EEXIST);
    EXPECT(errno_from_vfs, VFS_ERR_BUSY, -EBUSY);
    EXPECT(errno_from_vfs, VFS_ERR_NO_MEMORY, -ENOMEM);
    EXPECT(errno_from_vfs, VFS_ERR_IO, -EIO);
    EXPECT(errno_from_vfs, VFS_ERR_NAME, -ENAMETOOLONG);
    EXPECT(errno_from_vfs, VFS_ERR_TOO_DEEP, -ELOOP);
    EXPECT(errno_from_vfs, VFS_ERR_READ_ONLY, -EROFS);
    EXPECT(errno_from_vfs, VFS_ERR_NOT_EMPTY, -ENOTEMPTY);
    EXPECT(errno_from_vfs, VFS_ERR_NO_SPACE, -ENOSPC);
    EXPECT(errno_from_vfs, VFS_ERR_ACCESS, -EACCES);
    /* Documented fallback: an unrecognized status is an invalid argument. */
    EXPECT(errno_from_vfs, -999, -EINVAL);
    EXPECT(errno_from_vfs, 123, -EINVAL);

    /* FAT32 statuses (kernel/include/kernel/fat32.h). */
    EXPECT(errno_from_fat32, FAT32_OK, 0);
    EXPECT(errno_from_fat32, FAT32_ERR_INVALID, -EINVAL);
    EXPECT(errno_from_fat32, FAT32_ERR_NOT_FAT32, -EIO);
    EXPECT(errno_from_fat32, FAT32_ERR_IO, -EIO);
    EXPECT(errno_from_fat32, FAT32_ERR_NOT_FOUND, -ENOENT);
    EXPECT(errno_from_fat32, FAT32_ERR_NOT_DIR, -ENOTDIR);
    EXPECT(errno_from_fat32, FAT32_ERR_IS_DIR, -EISDIR);
    EXPECT(errno_from_fat32, FAT32_ERR_CORRUPT, -EIO);
    EXPECT(errno_from_fat32, FAT32_ERR_CLUSTER, -EIO);
    EXPECT(errno_from_fat32, FAT32_ERR_TOO_DEEP, -ELOOP);
    EXPECT(errno_from_fat32, FAT32_ERR_NAME, -ENAMETOOLONG);
    EXPECT(errno_from_fat32, FAT32_ERR_NO_MEMORY, -ENOMEM);
    EXPECT(errno_from_fat32, FAT32_ERR_NO_SPACE, -ENOSPC);
    EXPECT(errno_from_fat32, FAT32_ERR_EXISTS, -EEXIST);
    EXPECT(errno_from_fat32, -999, -EINVAL);
    EXPECT(errno_from_fat32, 123, -EINVAL);

    /* Object-manager statuses (kernel/include/kernel/object.h). */
    EXPECT(errno_from_object, OBJ_OK, 0);
    EXPECT(errno_from_object, OBJ_ERR_INVALID, -EINVAL);
    EXPECT(errno_from_object, OBJ_ERR_NOT_FOUND, -ENOENT);
    EXPECT(errno_from_object, OBJ_ERR_ACCESS, -EACCES);
    EXPECT(errno_from_object, OBJ_ERR_EXISTS, -EEXIST);
    EXPECT(errno_from_object, OBJ_ERR_NO_MEMORY, -ENOMEM);
    EXPECT(errno_from_object, OBJ_ERR_HANDLE, -EBADF);
    EXPECT(errno_from_object, OBJ_ERR_TOO_DEEP, -ELOOP);
    EXPECT(errno_from_object, -999, -EINVAL);
    EXPECT(errno_from_object, 123, -EINVAL);

    /*
     * IPC and shared memory have one generic failure value and can also
     * return a positive handle from create: failures map to -EINVAL and
     * non-negative values pass through unchanged.
     */
    EXPECT(errno_from_ipc, 0, 0);
    EXPECT(errno_from_ipc, 0x00010001, 0x00010001);
    EXPECT(errno_from_ipc, -1, -EINVAL);
    EXPECT(errno_from_ipc, -999, -EINVAL);

    EXPECT(errno_from_shmem, 0, 0);
    EXPECT(errno_from_shmem, 0x00010001, 0x00010001);
    EXPECT(errno_from_shmem, -1, -EINVAL);
    EXPECT(errno_from_shmem, -999, -EINVAL);

    printf("--------------\n");
    printf("%d passed, %d failed\n", tests_passed, tests_failed);

    return tests_failed == 0 ? 0 : 1;
}
