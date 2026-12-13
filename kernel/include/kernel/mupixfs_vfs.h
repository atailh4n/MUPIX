#ifndef KERNEL_MUPIXFS_VFS_H
#define KERNEL_MUPIXFS_VFS_H

#include <kernel/vfs.h>

/*
 * VFS adapter for the MUPIXFS initrd (kernel/fs/mupixfs.c).  Kept apart
 * from fs.h so the image parser stays free of VFS types.
 */
extern const vfs_fs_type_t mupixfs_fs_type;

#endif /* KERNEL_MUPIXFS_VFS_H */
