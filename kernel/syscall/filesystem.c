// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <arch/paging.h>
#include <arch/spinlock.h>

#include <kernel/errno.h>
#include <kernel/errno_map.h>
#include <kernel/audit.h>
#include <kernel/fd.h>
#include <kernel/task.h>
#include <kernel/vfs.h>

#include "internal.h"

#define IO_BOUNCE_CHUNK 512u

/*
 * Audit a failed file operation (plan 00 L12).  A missing name or an
 * existing one is ordinary control flow, everything else is a real access
 * problem worth a record.  The path is metadata; file content is never
 * logged (L13).
 */
static intptr_t fs_audit(intptr_t rc, const char *op, const char *path)
{
    if (rc < 0 && rc != -ENOENT && rc != -EEXIST)
        klog_audit(LOG_EVENT_VFS_ACCESS_ERROR, (int32_t)rc, "vfs", "%s %s",
                   op, path ? path : "?");
    return rc;
}

/*
 * File descriptors are small non-negative integers indexing the per-process
 * descriptor table (kernel/fs/fd.c).  The object handle behind an fd -- with
 * its slot generation -- is internal to that layer, so fds are reused like
 * POSIX ones and userland never sees a generation.
 *
 * This layer only validates/copies user arguments and forwards to fd_*
 * (kernel/fs/fd.c), which owns descriptor lifetime and VFS access.
 */
intptr_t sys_open(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                  uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    char path[256];
    uint32_t flags = (uint32_t)a1;
    const uint32_t fd_flags = flags & (FD_O_CLOEXEC | FD_O_NONBLOCK);
    int fd;

    const int plen = strncpy_from_user(path, (const char *)a0, sizeof(path));
    if (plen < 0)
        return plen;

    /*
     * O_CLOEXEC and O_NONBLOCK are descriptor flags, not VFS open flags:
     * strip them before the VFS sees the mode, then record them on the
     * new descriptor through fcntl.
     */
    flags &= ~(FD_O_CLOEXEC | FD_O_NONBLOCK);

    /* No flags means read-only, the only mode the read-only VFS needs. */
    if (flags == 0)
        flags = VFS_O_RDONLY;

    fd = fd_open(path, flags);
    if (fd >= 0)
    {
        if (fd_flags & FD_O_CLOEXEC)
            fd_fcntl(fd, FD_F_SETFD, FD_CLOEXEC);
        if (fd_flags & FD_O_NONBLOCK)
            fd_fcntl(fd, FD_F_SETFL, FD_O_NONBLOCK);
    }
    return fs_audit(fd, "open", path);
}

intptr_t sys_readfd(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;

    if ((intptr_t)a0 < 0 || a0 > 0x7FFFFFFFu)
        return -EBADF;
    if (!a1)
        return -EFAULT;
    if ((intptr_t)a2 <= 0 || a2 > 0x7FFFFFFFu)
        return -EINVAL;

    const int fd = (int)a0;
    uint8_t *ubuf = (uint8_t *)a1;
    const size_t total_req = (size_t)a2;
    uint8_t kbuf[IO_BOUNCE_CHUNK];
    size_t total_done = 0;

    if (!paging_user_range_in_bounds(a1, total_req))
        return -EFAULT;

    while (total_done < total_req)
    {
        size_t chunk = total_req - total_done;
        size_t got = 0;

        if (chunk > sizeof(kbuf))
            chunk = sizeof(kbuf);

        const int rc = fd_read(fd, kbuf, chunk, &got);
        if (rc < 0)
            return total_done > 0 ? (intptr_t)total_done : rc;
        if (got == 0)
            break;

        if (copy_to_user(ubuf + total_done, kbuf, got) < 0)
            return total_done > 0 ? (intptr_t)total_done : -EFAULT;

        total_done += got;
        /* Stop immediately on short read (pipes/console/IPC/EOF). */
        if (got < chunk)
            break;
    }

    return (intptr_t)total_done;
}

intptr_t sys_writefd(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;

    if ((intptr_t)a0 < 0 || a0 > 0x7FFFFFFFu)
        return -EBADF;
    if (!a1)
        return -EFAULT;
    if ((intptr_t)a2 <= 0 || a2 > 0x7FFFFFFFu)
        return -EINVAL;

    const int fd = (int)a0;
    const uint8_t *ubuf = (const uint8_t *)a1;
    const size_t total_req = (size_t)a2;
    uint8_t kbuf[IO_BOUNCE_CHUNK];
    size_t total_done = 0;

    if (!paging_user_range_in_bounds(a1, total_req))
        return -EFAULT;

    while (total_done < total_req)
    {
        size_t chunk = total_req - total_done;
        size_t wrote = 0;

        if (chunk > sizeof(kbuf))
            chunk = sizeof(kbuf);

        if (copy_from_user(kbuf, ubuf + total_done, chunk) < 0)
            return total_done > 0 ? (intptr_t)total_done : -EFAULT;

        const int rc = fd_write(fd, kbuf, chunk, &wrote);
        if (rc < 0)
            return total_done > 0 ? (intptr_t)total_done : rc;

        total_done += wrote;
        if (wrote < chunk)
            break;
    }

    return (intptr_t)total_done;
}

intptr_t sys_closefd(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    int fd;
    if (arg_to_fd(a0, &fd) < 0)
        return -EBADF;
    return fd_close(fd);
}

/**
 * sys_readdir - Read one directory entry
 * Args: a0 = fd, a1 = name buffer, a2 = capacity
 * Returns: 0 on success, -ENOENT at the end of the directory, or another
 * negative errno
 */
intptr_t sys_readdir(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;

    if ((intptr_t)a0 < 0 || a0 > 0x7FFFFFFFu)
        return -EBADF;
    if (!a1)
        return -EFAULT;
    if ((intptr_t)a2 <= 0 || a2 > 0x7FFFFFFFu)
        return -EINVAL;

    const int fd = (int)a0;
    char *uname = (char *)a1;
    size_t cap = (size_t)a2;
    char name[VFS_NAME_MAX + 1];
    size_t len;

    if (cap > sizeof(name))
        cap = sizeof(name);

    if (!paging_user_range_ok(a1, cap, true))
        return -EFAULT;

    uint32_t before_pos = 0;
    const int have_pos = (fd_dir_tell(fd, &before_pos) == 0);
    {
        const int rc = fd_readdir(fd, name, (size_t)cap);

        if (rc < 0)
            return rc;
    }

    len = strlen(name) + 1;
    if (copy_to_user(uname, name, len) < 0)
    {
        if (have_pos)
            fd_dir_restore_pos(fd, before_pos + 1u, before_pos);
        return -EFAULT;
    }
    return 0;
}

/**
 * sys_stat - Stat a path
 * Args: a0 = path, a1 = struct mupix_stat *
 * Returns: 0 on success or a negative errno
 */
intptr_t sys_stat(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                  uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    char path[256];
    struct mupix_stat st;

    const int plen = strncpy_from_user(path, (const char *)a0, sizeof(path));
    if (plen < 0)
        return plen;
    if (!paging_user_range_ok(a1, sizeof(st), true))
        return -EFAULT;
    {
        const int rc = fd_stat_path(path, &st);

        if (rc < 0)
            return rc;
    }
    if (copy_to_user((void *)a1, &st, sizeof(st)) < 0)
        return -EFAULT;
    return 0;
}

intptr_t sys_unlink(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    char path[256];

    const int plen = strncpy_from_user(path, (const char *)a0, sizeof(path));
    if (plen < 0)
        return plen;
    return fs_audit(fd_unlink_path(path), "unlink", path);
}

/*
 * mkdir(path): the mode argument is not part of this ABI yet.  FAT32 has
 * no permission bits, so there is nothing to forward; a1 is ignored.
 */
intptr_t sys_mkdir(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    char path[256];

    const int plen = strncpy_from_user(path, (const char *)a0, sizeof(path));
    if (plen < 0)
        return plen;
    return fs_audit(fd_mkdir_path(path), "mkdir", path);
}

/*
 * POSIX descriptor/IO surface (42..49, kernel/fs/fd.c).
 *
 * These only validate/copy user arguments and forward; the fd layer owns
 * descriptor lifetime, offset and pipe semantics.
 */
intptr_t sys_lseek(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;
    int fd, off, whence;
    if (arg_to_fd(a0, &fd) < 0)
        return -EBADF;
    if (arg_to_i32(a1, &off) < 0 || arg_to_i32(a2, &whence) < 0)
        return -EINVAL;
    return fd_lseek(fd, off, whence);
}

intptr_t sys_fstat(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    struct mupix_stat st;
    int fd;
    int rc;

    if (arg_to_fd(a0, &fd) < 0)
        return -EBADF;
    if (!paging_user_range_ok(a1, sizeof(st), true))
        return -EFAULT;

    rc = fd_fstat(fd, &st);
    if (rc < 0)
        return rc;

    if (copy_to_user((void *)a1, &st, sizeof(st)) < 0)
        return -EFAULT;
    return 0;
}

intptr_t sys_dup(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                 uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    int fd;
    if (arg_to_fd(a0, &fd) < 0)
        return -EBADF;
    return fd_dup(fd);
}

intptr_t sys_dup2(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                  uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    int oldfd, newfd;
    if (arg_to_fd(a0, &oldfd) < 0 || arg_to_fd(a1, &newfd) < 0)
        return -EBADF;
    return fd_dup2(oldfd, newfd);
}

intptr_t sys_dup3(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                  uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;
    int oldfd, newfd, flags;
    if (arg_to_fd(a0, &oldfd) < 0 || arg_to_fd(a1, &newfd) < 0)
        return -EBADF;
    if (arg_to_i32(a2, &flags) < 0)
        return -EINVAL;
    return fd_dup3(oldfd, newfd, flags);
}

intptr_t sys_pipe2(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    int fds[2];
    int flags;
    int rc;

    if (arg_to_i32(a1, &flags) < 0)
        return -EINVAL;

    /* Validate before creating anything: a bad pointer must leak nothing. */
    if (!paging_user_range_ok(a0, sizeof(fds), true))
        return -EFAULT;

    rc = fd_pipe2(fds, flags);
    if (rc < 0)
        return rc;

    if (copy_to_user((void *)a0, fds, sizeof(fds)) < 0)
    {
        /* The user will never see the descriptors: close both. */
        fd_close(fds[0]);
        fd_close(fds[1]);
        return -EFAULT;
    }
    return 0;
}

intptr_t sys_getdents64(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                        uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;

    if ((intptr_t)a0 < 0 || a0 > 0x7FFFFFFFu)
        return -EBADF;
    if (!a1)
        return -EFAULT;
    if ((intptr_t)a2 <= 0 || a2 > 0x7FFFFFFFu)
        return -EINVAL;

    const int fd = (int)a0;
    void *ubuf = (void *)a1;
    size_t cap = (size_t)a2;
    uint8_t kbuf[IO_BOUNCE_CHUNK];

    if (cap > sizeof(kbuf))
        cap = sizeof(kbuf);
    if (!paging_user_range_ok(a1, cap, true))
        return -EFAULT;

    uint32_t before_pos = 0;
    const int have_pos = (fd_dir_tell(fd, &before_pos) == 0);

    const intptr_t rc = fd_getdents64(fd, kbuf, cap);
    if (rc <= 0)
        return rc;

    if (copy_to_user(ubuf, kbuf, (size_t)rc) < 0)
    {
        uint32_t after_pos = 0;
        if (have_pos && fd_dir_tell(fd, &after_pos) == 0)
            fd_dir_restore_pos(fd, after_pos, before_pos);
        return -EFAULT;
    }
    return rc;
}

intptr_t sys_fcntl(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;
    int fd, cmd, arg;
    if (arg_to_fd(a0, &fd) < 0)
        return -EBADF;
    if (arg_to_i32(a1, &cmd) < 0 || arg_to_i32(a2, &arg) < 0)
        return -EINVAL;
    return fd_fcntl(fd, cmd, arg);
}

/*
 * Working directory (task A2).
 *
 *   50 chdir(path)       -> 0, or a negative errno
 *   51 getcwd(buf, size) -> 0, or -ERANGE (-EFAULT for a bad buffer)
 *   52 fchdir(fd)        -> -ENOTSUP after validating the descriptor
 *
 * chdir stores the CANONICAL normalized path, so getcwd always returns
 * an absolute path with no "." or ".." components.  The path argument is
 * resolved against the current cwd first, exactly like the fd layer
 * resolves open/stat/unlink/mkdir paths.
 */
intptr_t sys_chdir(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    char path[256];
    char resolved[VFS_PATH_MAX];
    vfs_inode_t *inode = NULL;
    task_t *current;
    int rc;

    const int plen = strncpy_from_user(path, (const char *)a0, sizeof(path));
    if (plen < 0)
        return plen;

    rc = vfs_path_from_cwd(path, resolved, sizeof(resolved));
    if (rc != VFS_OK)
        return errno_from_vfs(rc);

    rc = vfs_lookup(resolved, &inode);
    if (rc != VFS_OK)
        return errno_from_vfs(rc);
    if (inode->type != VFS_DIR)
    {
        vfs_inode_dereference(inode);
        return -ENOTDIR;
    }
    rc = vfs_permission(inode, VFS_MAY_EXEC);
    vfs_inode_dereference(inode);
    if (rc != VFS_OK)
        return errno_from_vfs(rc);

    current = task_get_current();
    if (!current || !current->proc)
        return -ESRCH;
    if (strlen(resolved) + 1 > sizeof(current->proc->cwd))
        return -ENAMETOOLONG;
    {
        uint32_t flags;
        spin_lock_irqsave(&current->proc->cwd_lock, &flags);
        strcpy(current->proc->cwd, resolved);
        spin_unlock_irqrestore(&current->proc->cwd_lock, flags);
    }
    return 0;
}

intptr_t sys_getcwd(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    char *buf = (char *)a0;
    const size_t size = (size_t)a1;
    task_t *current = task_get_current();
    char snapshot[VFS_PATH_MAX];
    size_t len;

    if (!buf)
        return -EFAULT;

    if (current && current->proc)
    {
        uint32_t flags;
        spin_lock_irqsave(&current->proc->cwd_lock, &flags);
        strcpy(snapshot, current->proc->cwd[0] ? current->proc->cwd : "/");
        spin_unlock_irqrestore(&current->proc->cwd_lock, flags);
    }
    else
    {
        strcpy(snapshot, "/");
    }

    len = strlen(snapshot) + 1;
    if (size < len)
        return -ERANGE;
    if (copy_to_user(buf, snapshot, len) < 0)
        return -EFAULT;
    return 0;
}

intptr_t sys_fchdir(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    int fd;
    if (arg_to_fd(a0, &fd) < 0)
        return -EBADF;
    return fd_fchdir(fd);
}

/*
 * openat(dirfd, path, flags, mode) - the path-based open with an explicit
 * directory descriptor.
 *
 * Only AT_FDCWD is meaningful: the VFS resolves relative paths against
 * the caller's cwd and keeps no path per inode, so a real directory fd
 * cannot be turned back into a path (fchdir has the same limit).  Any
 * other dirfd is -EBADF.  mode is ignored, like mkdir's.
 */
intptr_t sys_openat(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;

    if ((intptr_t)a0 != (intptr_t)AT_FDCWD && (int32_t)a0 != AT_FDCWD)
        return -EBADF;
    /* Reject upper-bit garbage on 64-bit targets unless sign-extended AT_FDCWD. */
    if ((intptr_t)a0 != (intptr_t)AT_FDCWD && a0 != (uintptr_t)(uint32_t)AT_FDCWD)
        return -EBADF;

    return sys_open(a1, a2, 0, 0, 0, 0);
}

/*
 * Path-based metadata syscalls (Auth-A A8): chmod/chown and the ACL
 * get/set/delete trio.  The path resolves against the caller's working
 * directory exactly like open/stat; the DAC decision lives in the VFS
 * (vfs_chmod/vfs_chown/vfs_acl_*), which returns a negative errno.
 */
static int resolve_path_arg(const char *uarg, char *out, size_t cap)
{
    char raw[256];
    int plen = strncpy_from_user(raw, uarg, sizeof(raw));
    int rc;

    if (plen < 0)
        return plen;
    rc = vfs_path_from_cwd(raw, out, cap);
    return rc == VFS_OK ? 0 : errno_from_vfs(rc);
}

intptr_t sys_chmod(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    char path[VFS_PATH_MAX];
    vfs_inode_t *inode = NULL;
    uint32_t mode;
    int rc;

    if (arg_to_u32(a1, &mode) < 0)
        return -EINVAL;
    rc = resolve_path_arg((const char *)a0, path, sizeof(path));
    if (rc < 0)
        return rc;
    rc = vfs_lookup(path, &inode);
    if (rc != VFS_OK)
        return errno_from_vfs(rc);

    rc = vfs_chmod(inode, (uint16_t)(mode & 07777u));
    vfs_inode_dereference(inode);
    return rc;
}

intptr_t sys_fchmod(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    int fd;
    uint32_t mode;

    if (arg_to_fd(a0, &fd) < 0)
        return -EBADF;
    if (arg_to_u32(a1, &mode) < 0)
        return -EINVAL;
    return fd_chmod(fd, (uint16_t)(mode & 07777u));
}

/* uid/gid: (uid_t)-1 / (gid_t)-1 leave the field unchanged (POSIX). */
intptr_t sys_chown(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;

    char path[VFS_PATH_MAX];
    vfs_inode_t *inode = NULL;
    int uid, gid;
    int rc;

    if (arg_to_i32(a1, &uid) < 0 || arg_to_i32(a2, &gid) < 0)
        return -EINVAL;
    rc = resolve_path_arg((const char *)a0, path, sizeof(path));
    if (rc < 0)
        return rc;
    rc = vfs_lookup(path, &inode);
    if (rc != VFS_OK)
        return errno_from_vfs(rc);

    rc = vfs_chown(inode, uid == -1 ? (uid_t)-1 : (uid_t)uid,
                   gid == -1 ? (gid_t)-1 : (gid_t)gid);
    vfs_inode_dereference(inode);
    return rc;
}

intptr_t sys_fchown(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;

    int fd, uid, gid;

    if (arg_to_fd(a0, &fd) < 0)
        return -EBADF;
    if (arg_to_i32(a1, &uid) < 0 || arg_to_i32(a2, &gid) < 0)
        return -EINVAL;
    return fd_chown(fd, uid == -1 ? (uid_t)-1 : (uid_t)uid,
                    gid == -1 ? (gid_t)-1 : (gid_t)gid);
}

intptr_t sys_acl_get(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    char path[VFS_PATH_MAX];
    vfs_inode_t *inode = NULL;
    acl_info_t info;
    acl_t *acl = NULL;
    int rc;

    if (!a1 || !paging_user_range_ok(a1, sizeof(info), true))
        return -EFAULT;
    rc = resolve_path_arg((const char *)a0, path, sizeof(path));
    if (rc < 0)
        return rc;
    rc = vfs_lookup(path, &inode);
    if (rc != VFS_OK)
        return errno_from_vfs(rc);

    rc = vfs_acl_get(inode, &acl);
    vfs_inode_dereference(inode);
    if (rc < 0)
        return rc;

    rc = acl_export(acl, &info);
    acl_put(acl);
    if (rc < 0)
        return rc;
    if (copy_to_user((void *)a1, &info, sizeof(info)) < 0)
        return -EFAULT;
    return 0;
}

intptr_t sys_acl_set(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    char path[VFS_PATH_MAX];
    vfs_inode_t *inode = NULL;
    acl_info_t info;
    acl_t *acl;
    int rc;

    if (!a1 || !paging_user_range_ok(a1, sizeof(info), false))
        return -EFAULT;
    if (copy_from_user(&info, (const void *)a1, sizeof(info)) < 0)
        return -EFAULT;

    acl = acl_import(&info);
    if (!acl)
        return -EINVAL;

    rc = resolve_path_arg((const char *)a0, path, sizeof(path));
    if (rc < 0)
    {
        acl_put(acl);
        return rc;
    }
    rc = vfs_lookup(path, &inode);
    if (rc != VFS_OK)
    {
        acl_put(acl);
        return errno_from_vfs(rc);
    }

    rc = vfs_acl_set(inode, acl);
    vfs_inode_dereference(inode);
    acl_put(acl);
    return rc;
}

intptr_t sys_acl_delete(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                        uintptr_t a3, uintptr_t a4, uintptr_t a5)
{    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    char path[VFS_PATH_MAX];
    vfs_inode_t *inode = NULL;
    int rc;

    rc = resolve_path_arg((const char *)a0, path, sizeof(path));
    if (rc < 0)
        return rc;
    rc = vfs_lookup(path, &inode);
    if (rc != VFS_OK)
        return errno_from_vfs(rc);

    rc = vfs_acl_delete(inode);
    vfs_inode_dereference(inode);
    return rc;
}

/*
 * rename(oldpath, newpath) - the kernel VFS rename (139).
 *
 * The libc rename() speaks the userspace FS server protocol; this entry
 * point is the namespace operation itself (providers, mount flags, EXDEV
 * across mounts).  Both paths resolve against the caller's cwd/root.
 */
intptr_t sys_rename(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    char old_path[VFS_PATH_MAX];
    char new_path[VFS_PATH_MAX];
    int rc;

    (void)a2; (void)a3; (void)a4; (void)a5;

    rc = resolve_path_arg((const char *)a0, old_path, sizeof(old_path));
    if (rc < 0)
        return rc;
    rc = resolve_path_arg((const char *)a1, new_path, sizeof(new_path));
    if (rc < 0)
        return rc;
    return errno_from_vfs(vfs_rename(old_path, new_path));
}
