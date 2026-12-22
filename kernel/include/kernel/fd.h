// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_FD_H
#define KERNEL_FD_H

#include <stddef.h>
#include <stdint.h>

#include <kernel/object.h>
#include <kernel/vfs.h>

/* Descriptors are indices 0..FD_MAX-1 into process_t.fd_map. */
#define FD_MAX 64

struct sched_task;

/**
 * File-descriptor layer.
 *
 * A descriptor is a SMALL NON-NEGATIVE INTEGER (0..FD_MAX-1) indexing the
 * per-process descriptor table.  Each entry maps to an object handle
 * (kernel/object.h) in the same process's handle table; the handle value
 * (with its slot generation) is never exposed to userland again.  Generation
 * protection now lives at the handle layer: a closed descriptor's number is
 * reused, but the stale handle behind it never resolves to a new object.
 *
 * Allocation follows POSIX: the lowest free fd number is returned, so 0, 1
 * and 2 are the standard descriptors and dup2 can install any object onto
 * them.  The table is `process_t.fd_map` (0 = free) plus the
 * fd_cloexec/fd_nonblock bitmaps, all indexed by fd NUMBER.
 *
 * Every open descriptor owns exactly one "vfs_file" object whose body holds
 * one vfs_file_t (or a pipe/endpoint/shm/console object).
 *
 * Sharing: the object, not the fd slot, is the unit of sharing.  fork
 * duplicates the handle table and copies fd_map verbatim, so parent and child
 * share the same vfs_file_t and therefore the same read offset, exactly like
 * POSIX fork inheritance.  dup/dup2 duplicate the underlying handle, which
 * shares the same object (and file offset).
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
 *   type  - MUPIX_S_IFREG (0), MUPIX_S_IFDIR (1), MUPIX_S_IFCHR (2) or
 *           MUPIX_S_IFBLK (3)
 *   size  - file size in bytes (0 for directories and device nodes)
 *   mode  - permission bits
 *   nlink - link count
 *   uid   - owner (boot policy verification needs it)
 *   gid   - owning group
 *   rdev  - device id of a character/block node, 0 otherwise
 */
struct mupix_stat {
    uint32_t ino;
    uint32_t type;
    uint32_t size;
    uint32_t mode;
    uint32_t nlink;
    uint32_t uid;
    uint32_t gid;
    uint32_t rdev;
};

#define MUPIX_S_IFREG 0u
#define MUPIX_S_IFDIR 1u
#define MUPIX_S_IFCHR 2u
#define MUPIX_S_IFBLK 3u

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
#define FD_F_ENDPOINT_STATUS 2048 /* live: 0, dead: -EPIPE, wrong type: -EINVAL */

/**
 * fd_open - Resolve @path through the VFS and install a descriptor
 *
 * @flags uses the VFS_O_* bits from vfs.h.  Returns the descriptor (a small
 * non-negative fd number) or a NEGATIVE ERRNO (kernel/errno.h), e.g.
 * -ENOENT for a missing path, -EACCES for a permission denial, -EBADF
 * when the process has no handle table or -EMFILE when the fd table is full.
 * On every error path the opened vfs_file_t is closed and no object is left
 * behind.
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
 * fd_dir_tell / fd_dir_restore_pos - Save and conditionally roll back a
 * directory cursor when a subsequent copy_to_user() faults.
 */
int fd_dir_tell(int fd, uint32_t *pos_out);
void fd_dir_restore_pos(int fd, uint32_t expected_after, uint32_t old_pos);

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

/** fd_dup - Duplicate @fd into the lowest free fd; new fd or -errno. */
int fd_dup(int fd);

/**
 * fd_dup2 - Make @newfd a duplicate of @oldfd
 *
 * @newfd is closed first when its slot is occupied.  If both name the same
 * fd nothing happens and @oldfd is returned.  The returned fd is always
 * @newfd (POSIX); the underlying handle is private.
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

/*
 * Object-table bridge.
 *
 * fd_get_object() is the ONE translation from an fd number to the object
 * behind it (the handle table itself stays private to this layer).  The
 * other subsystems that used to treat an fd as a handle -- IPC, shared
 * memory and the restrict syscall -- resolve through it.
 */

/**
 * fd_get_object - Resolve @fd to a REFERENCED object
 *
 * @access is the required access mask (OBJECT_ACCESS_*).  Returns a
 * referenced object (caller MUST call object_dereference()) or NULL for an
 * out-of-range/free fd or when the handle lacks @access.
 */
object_header_t *fd_get_object(int fd, uint32_t access);

/**
 * fd_get_object_err - Like fd_get_object(), distinguishing -EBADF vs -EACCES
 *
 * Returns 0 with a referenced object in @*out, -EBADF for an invalid/closed
 * descriptor, or -EACCES when the descriptor is open but lacks @access.
 */
int fd_get_object_err(int fd, uint32_t access, object_header_t **out);

/**
 * fd_open_object_at - Open @name below @dir and install a descriptor atomically
 *
 * Resolves @name below @dir with @access under the current process's uid,
 * allocates a handle and fd slot under proc->fd_lock, and returns the new
 * fd or a negative errno.
 */
int fd_open_object_at(object_header_t *dir, const char *name, uint32_t access);

/**
 * fd_install_object - Install @object in the lowest free fd
 *
 * @object must carry one reference owned by the caller; on success the fd
 * table takes ownership of it (like object_handle_insert_granted).  @granted
 * is the access mask stored on the handle.  Returns the fd or a negative
 * errno (-EMFILE when full); on failure the caller still owns @object.
 */
int fd_install_object(object_header_t *object, uint32_t granted_access);

/**
 * fd_install_object_for_task - Install @object into @target's fd table
 *
 * Same ownership contract as fd_install_object(), targeting @target->proc.
 * Safe to call without holding any IPC endpoint lock.
 */
int fd_install_object_for_task(struct sched_task *target,
                               object_header_t *object,
                               uint32_t granted_access);

/**
 * fd_close_for_task - Close @fd in @target's process table
 *
 * Used by IPC v2 to roll back a newly installed capability fd if delivery
 * fails or faults before reaching userland.
 */
int fd_close_for_task(struct sched_task *target, int fd);

/**
 * Sentinel for fd_resolve_for_transfer(): preserve sender's granted rights.
 */
#define FD_TRANSFER_RIGHTS_SAME 0xFFFFFFFFu

/**
 * fd_resolve_for_transfer - Validate and pin @cap_fd before IPC v2 queueing
 *
 * Resolves @cap_fd in @sender's table, requires OBJECT_ACCESS_TRANSFER, checks
 * that @req_rights (unless FD_TRANSFER_RIGHTS_SAME) is a subset of the
 * sender's granted mask (returning -EACCES otherwise), and returns a pinned
 * reference in @*out_obj and the effective rights in @*out_rights.
 * @cap_fd == -1 succeeds with @*out_obj = NULL and @*out_rights = 0.
 */
int fd_resolve_for_transfer(struct sched_task *sender, int cap_fd,
                            uint32_t req_rights,
                            object_header_t **out_obj,
                            uint32_t *out_rights);

/**
 * fd_install_handle - Install an already-created handle in the lowest free fd
 * @handle: a handle in the current process's table, carrying its own
 *          reference (as returned by object_open)
 *
 * The descriptor table takes over the handle's reference on success.
 * Returns the fd, or -EMFILE when the table is full (the caller keeps and
 * must close the handle).
 */
int fd_install_handle(handle_t handle);

/**
 * fd_restrict - Install a rights-reduced duplicate of @fd
 *
 * Same as fd_get_object() for validation, then object_handle_restrict()
 * and a fresh fd for the result.  Returns the new fd or -errno.
 */
int fd_restrict(int fd, uint32_t mask);

/**
 * fd_capability_transfer - Move @cap_fd from @sender to @receiver
 *
 * @cap_fd is a descriptor in @sender's table, or -1 for "no capability".
 * The sender is explicit because the transfer can run in the receiver's
 * context (a staged message taken by recv), where the current task is not
 * the one that named the capability.  On success *out_fd receives the
 * receiver's new fd (or -1).  Used by IPC send/recv.
 */
int fd_capability_transfer(struct sched_task *sender, int cap_fd,
                           struct sched_task *receiver, int *out_fd);

/**
 * fd_install_console_std - Ensure fds 0/1/2 are console objects
 *
 * Called at user-mode entry (i386 enter_user_mode, riscv64 task_execve).
 * Installs only the missing ones: fd 0 granted READ, fd 1 and 2 granted
 * WRITE.  exec therefore KEEPS existing 0/1/2 and re-creates any that are
 * missing (a deliberate deviation from POSIX close-on-exec semantics for
 * the standard descriptors, so the shell and libc always have a console).
 */
void fd_install_console_std(void);

/*
 * Descriptor-based metadata operations (Auth-A A8).  Each resolves @fd to
 * its VFS file, requires the handle right below (attenuation: a handle
 * restricted further cannot change metadata), then runs the VFS check:
 *
 *   fd_chmod / fd_chown / fd_acl_set / fd_acl_delete  require WRITE
 *   fd_acl_get                                       requires READ
 *
 * The DAC decision itself is in kernel/fs/vfs.c (R_SETATTR / chown rules).
 * All return 0 on success or a negative errno (-EBADF, -EACCES, -EPERM,
 * -EROFS, -EINVAL, -ENOTSUP ...).
 */
int fd_chmod(int fd, uint16_t mode);
int fd_chown(int fd, uid_t uid, gid_t gid);
int fd_acl_get(int fd, acl_t **out);
int fd_acl_set(int fd, const acl_t *acl);
int fd_acl_delete(int fd);

#endif /* KERNEL_FD_H */
