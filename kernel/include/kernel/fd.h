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

/*
 * Userspace O_* bits the fd layer handles itself (mirrored in
 * libc/include/fcntl.h).  They are NOT VFS open flags: sys_open strips
 * them before vfs_open and records them per descriptor instead.
 *
 *   O_NONBLOCK - a pipe read/write returns -EAGAIN instead of blocking
 *   O_CLOEXEC  - the descriptor is closed at execve
 */
#define FD_O_NONBLOCK 0x800u
#define FD_O_CLOEXEC  0x80000u

/* fcntl(2) FD_* flag (F_GETFD/F_SETFD). */
#define FD_CLOEXEC 1

/* lseek(2) whence values. */
#define FD_SEEK_SET 0
#define FD_SEEK_CUR 1
#define FD_SEEK_END 2

/* fcntl(2) commands (Linux/musl numbering). */
#define FD_F_DUPFD          0
#define FD_F_GETFD          1
#define FD_F_SETFD          2
#define FD_F_GETFL          3
#define FD_F_SETFL          4
#define FD_F_DUPFD_CLOEXEC  1030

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

/**
 * fd_fchdir - Set the working directory from an open descriptor
 *
 * Resolves @fd to a VFS directory handle (-EBADF for a non-file handle,
 * -ENOTDIR for a regular file) and then returns -ENOTSUP: the VFS keeps
 * no path in an inode (an inode can be reached through several paths and
 * mount traversal is lexical), and the filesystems provide no parent
 * links, so the path of an open directory cannot be reconstructed.
 * Callers that know the path should use chdir() instead.
 */
int fd_fchdir(int fd);

/**
 * fd_lseek - Reposition the offset of @fd
 *
 * @offset is relative to SEEK_SET (0), SEEK_CUR (1, the current position)
 * or SEEK_END (2, the file size).  A negative result or a position past
 * the end of a read-only file is rejected with -EINVAL; a descriptor that
 * is not a VFS file (a pipe or endpoint) returns -ESPIPE.  Returns the new
 * offset.
 */
int fd_lseek(int fd, int offset, int whence);

/** fd_fstat - Stat the open file behind @fd into @out; 0 or -errno. */
int fd_fstat(int fd, struct mupix_stat *out);

/** fd_dup - Duplicate @fd into the lowest free slot; new fd or -errno. */
int fd_dup(int fd);

/**
 * fd_dup2 - Make @newfd a duplicate of @oldfd
 *
 * @newfd is closed first when its slot is occupied.  If both name the same
 * slot nothing happens and @oldfd is returned.  Returns the installed
 * handle (its generation may differ from @newfd's) or -errno.
 */
int fd_dup2(int oldfd, int newfd);

/**
 * fd_dup3 - Like fd_dup2, but @oldfd == @newfd is -EINVAL
 *
 * @flags may only contain FD_O_CLOEXEC; anything else is -EINVAL.
 */
int fd_dup3(int oldfd, int newfd, int flags);

/**
 * fd_pipe2 - Create a pipe, install both ends, honor @flags
 *
 * @fds receives { read end, write end }.  @flags may contain
 * FD_O_CLOEXEC and FD_O_NONBLOCK (applied to both ends); other bits are
 * -EINVAL.  Returns 0 or -errno.
 */
int fd_pipe2(int fds[2], int flags);

/**
 * fd_getdents64 - Read directory entries of @fd as Linux dirent64 records
 *
 * @buf is a kernel-accessible buffer of @len bytes (the syscall layer has
 * validated and SUM-bracketed the user range).  Entries come from
 * vfs_readdir with the file position as the entry index; records are
 * 8-byte aligned.  d_type is DT_UNKNOWN because the VFS readdir only
 * yields a name and an inode number.  Returns the bytes written, 0 at the
 * end of the directory, -ENOTDIR for a non-directory or another -errno.
 */
int fd_getdents64(int fd, void *buf, size_t len);

/**
 * fd_fcntl - Descriptor control
 *
 * Supports F_DUPFD, F_GETFD, F_SETFD, F_GETFL, F_SETFL (only O_NONBLOCK
 * changes) and F_DUPFD_CLOEXEC.  Anything else is -EINVAL.
 */
int fd_fcntl(int fd, int cmd, int arg);

/**
 * fd_close_cloexec - Close every FD_CLOEXEC descriptor of this task
 *
 * Called by execve on both architectures before the new image is entered.
 * Goes through the normal close path (object_close), so a pipe end is
 * accounted for and blocked peers are woken.
 */
void fd_close_cloexec(void);

#endif /* KERNEL_FD_H */
