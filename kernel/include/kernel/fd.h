#ifndef KERNEL_FD_H
#define KERNEL_FD_H

#include <stddef.h>
#include <stdint.h>

#include <kernel/vfs.h>

/**
 * File-descriptor layer.
 *
 * A descriptor is an object handle (kernel/object.h) in the current
 * process's handle table.  Every open descriptor owns exactly one
 * "vfs_file" object whose body holds one vfs_file_t.
 *
 * Sharing: the object, not the handle slot, is the unit of sharing.  fork
 * duplicates the handle into a new table (a fresh slot holding one more
 * reference to the SAME object), so parent and child share the same
 * vfs_file_t and therefore the same read offset, exactly like POSIX
 * fork/dup inheritance.  The slots are independent: closing one side only
 * drops its handle.  The vfs_file_t is closed by the object's destroy
 * callback when the last handle is closed, or when the process's handle
 * table is destroyed at reap -- exactly once.
 *
 * Handle values carry a slot generation in the high 16 bits, so fds are
 * not sequential.  Userspace treats them as opaque: only fd < 0 means an
 * error.  Slot 0 is never allocated; fds 1 and 2 are not handles here,
 * they stay console special cases in the write syscall.
 *
 * Buffers passed to fd_read()/fd_write() must be memory the kernel can
 * access.  For user buffers the syscall layer validates the whole range
 * (paging_user_range_ok) before calling in; kernel callers pass kernel
 * addresses directly.
 */

/*
 * stat(2) result.  The layout is shared ABI and is mirrored verbatim in
 * libc/include/unistd.h:
 *
 *   ino   - filesystem inode number
 *   type  - MUPIX_S_IFREG (0) or MUPIX_S_IFDIR (1)
 *   size  - file size in bytes (0 for directories)
 *   mode  - permission bits (not enforced yet)
 *   nlink - link count
 */
struct mupix_stat {
    uint32_t ino;
    uint32_t type;
    uint32_t size;
    uint32_t mode;
    uint32_t nlink;
};

#define MUPIX_S_IFREG 0u
#define MUPIX_S_IFDIR 1u

/**
 * fd_open - Resolve @path through the VFS and install a descriptor
 *
 * @flags uses the VFS_O_* bits from vfs.h.  Returns the descriptor (a
 * positive handle value) or a NEGATIVE ERRNO (kernel/errno.h), e.g.
 * -ENOENT for a missing path, -EACCES for a permission denial or -EBADF
 * when the process has no handle table.  On every error path the opened
 * vfs_file_t is closed and no object is left behind.
 */
int fd_open(const char *path, uint32_t flags);

/** fd_read - Read from @fd into kernel buffer @buf; @done gets the count. */
int fd_read(int fd, void *buf, size_t len, size_t *done);

/** fd_write - Write from @buf to @fd; @done gets the count. */
int fd_write(int fd, const void *buf, size_t len, size_t *done);

/** fd_close - Close @fd.  Returns 0 or -EBADF for an invalid/stale handle. */
int fd_close(int fd);

/**
 * fd_readdir - Read the next entry of directory @fd
 *
 * Copies the NUL-terminated name into @name (at most @cap bytes).  Returns
 * 0 on success, -ENOENT at the end of the directory, -ENOTDIR on a
 * non-directory or -EBADF for an invalid handle.
 */
int fd_readdir(int fd, char *name, size_t cap);

/**
 * fd_stat_path - Stat @path (path-based, chosen over fd-based)
 *
 * The stat syscall names a path, so the fd layer exposes the path form and
 * resolves it through the VFS.  Returns 0 or a negative errno.
 */
int fd_stat_path(const char *path, struct mupix_stat *out);

/** fd_unlink_path - Remove @path through the VFS; 0 or a negative errno. */
int fd_unlink_path(const char *path);

/** fd_mkdir_path - Create directory @path through the VFS; 0 or a negative errno. */
int fd_mkdir_path(const char *path);

#endif /* KERNEL_FD_H */
