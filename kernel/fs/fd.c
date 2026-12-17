// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/fd.h>

#include <kernel/console.h>
#include <kernel/errno_map.h>
#include <kernel/ipc.h>
#include <kernel/object.h>
#include <kernel/pipe.h>
#include <kernel/sched.h>
#include <kernel/task.h>
#include <kernel/vfs.h>

#include <arch/spinlock.h>
#include <string.h>

/**
 * Descriptor layer: a small-integer fd table in front of the object handles.
 *
 * process_t.fd_map[] maps an fd number (0..FD_MAX-1) to one object
 * handle; 0 means free.  The handle value is an implementation detail of
 * this file: userland only ever sees the index, so fds are sequential-ish,
 * start at 0 and are reused the POSIX way.  Generation protection stays at
 * the handle layer (a stale handle never resolves to a reused slot).
 *
 * Every subsystem that used to treat an fd as a handle resolves through
 * fd_get_object() (or the fd_* helpers built on it) instead.
 *
 * Errors are returned as NEGATIVE ERRNO (kernel/errno.h): the VFS and
 * object-manager statuses are translated here, at the fd boundary, so the
 * syscall layer can pass them through unchanged.  Success values (a
 * descriptor, a byte count, 0) are unchanged.
 *
 * SMP: a descriptor table belongs to one process and is only touched by a
 * thread of it (plus fork/reap, which run in that same parent, and the
 * capability handoff, where the receiver is blocked).  Threads of a process
 * share it; fork duplicates it.  The shared vfs_file_t behind duplicated
 * handles is protected by its own lock.
 */

typedef struct vfs_file_body {
    vfs_file_t *file;
} vfs_file_body_t;

static void vfs_file_destroy(object_header_t *object)
{
    vfs_file_body_t *body = object_body(object);

    if (body && body->file)
    {
        vfs_close(body->file);
        body->file = NULL;
    }
}

static object_type_t vfs_file_object_type = {
    .name = "vfs_file",
    .parse = NULL,          /* a file cannot contain a path */
    .destroy = vfs_file_destroy,
};

/* ------------------------------------------------------------------ */
/* fd table helpers                                                    */
/* ------------------------------------------------------------------ */

static int fd_in_range(int fd)
{
    return fd >= 0 && fd < FD_MAX;
}

static int fd_cloexec_get_locked(const process_t *proc, int fd)
{
    return (int)((proc->fd_cloexec >> (uint32_t)fd) & 1u);
}

static void fd_cloexec_set_locked(process_t *proc, int fd, int on)
{
    if (on)
        proc->fd_cloexec |= (uint64_t)1 << (uint32_t)fd;
    else
        proc->fd_cloexec &= ~((uint64_t)1 << (uint32_t)fd);
}

static int fd_nonblock_get_locked(const process_t *proc, int fd)
{
    return (int)((proc->fd_nonblock >> (uint32_t)fd) & 1u);
}

static void fd_nonblock_set_locked(process_t *proc, int fd, int on)
{
    if (on)
        proc->fd_nonblock |= (uint64_t)1 << (uint32_t)fd;
    else
        proc->fd_nonblock &= ~((uint64_t)1 << (uint32_t)fd);
}

static void fd_flags_clear_locked(process_t *proc, int fd)
{
    fd_cloexec_set_locked(proc, fd, 0);
    fd_nonblock_set_locked(proc, fd, 0);
}

static int fd_nonblock_get(int fd)
{
    task_t *task = task_get_current();
    uint32_t irq;
    int val;

    if (!task || !task->proc || !fd_in_range(fd))
        return 0;
    spin_lock_irqsave(&task->proc->fd_lock, &irq);
    val = fd_nonblock_get_locked(task->proc, fd);
    spin_unlock_irqrestore(&task->proc->fd_lock, irq);
    return val;
}

static void fd_cloexec_set(int fd, int on)
{
    task_t *task = task_get_current();
    uint32_t irq;

    if (!task || !task->proc || !fd_in_range(fd))
        return;
    spin_lock_irqsave(&task->proc->fd_lock, &irq);
    fd_cloexec_set_locked(task->proc, fd, on);
    spin_unlock_irqrestore(&task->proc->fd_lock, irq);
}

static void fd_nonblock_set(int fd, int on)
{
    task_t *task = task_get_current();
    uint32_t irq;

    if (!task || !task->proc || !fd_in_range(fd))
        return;
    spin_lock_irqsave(&task->proc->fd_lock, &irq);
    fd_nonblock_set_locked(task->proc, fd, on);
    spin_unlock_irqrestore(&task->proc->fd_lock, irq);
}

/* Lowest free fd number, or -1 when the table is full.  Caller holds fd_lock. */
static int fd_slot_alloc_locked(const process_t *proc)
{
    for (int fd = 0; fd < FD_MAX; fd++)
    {
        if (proc->fd_map[fd] == OBJECT_HANDLE_INVALID)
            return fd;
    }
    return -1;
}

object_header_t *fd_get_object(int fd, uint32_t access)
{
    task_t *task = task_get_current();
    object_header_t *obj = NULL;
    uint32_t irq;

    if (!task || !task->proc || !fd_in_range(fd))
        return NULL;

    spin_lock_irqsave(&task->proc->fd_lock, &irq);
    if (task->proc->objects && task->proc->fd_map[fd] != OBJECT_HANDLE_INVALID)
    {
        obj = object_from_handle(task->proc->objects, task->proc->fd_map[fd],
                                 access);
        if (obj)
            object_reference(obj);
    }
    spin_unlock_irqrestore(&task->proc->fd_lock, irq);
    return obj;
}

/*
 * Resolve @fd to its VFS file body AND return the referenced object in
 * *out_obj.  Caller MUST call object_dereference(*out_obj) on success.
 */
static vfs_file_body_t *fd_body_ref(int fd, uint32_t access,
                                    object_header_t **out_obj)
{
    object_header_t *object = fd_get_object(fd, access);
    vfs_file_body_t *body;

    if (!object)
        return NULL;
    if (object->type != &vfs_file_object_type)
    {
        object_dereference(object);
        return NULL;
    }

    body = object_body(object);
    if (!body || !body->file)
    {
        object_dereference(object);
        return NULL;
    }

    *out_obj = object;
    return body;
}

int fd_install_object(object_header_t *object, uint32_t granted_access)
{
    task_t *task = task_get_current();
    object_handle_table_t *table;
    handle_t handle;
    uint32_t irq;
    int fd;
    int rc;

    if (!task || !task->proc || !object)
        return -EINVAL;

    table = task_handle_table();
    if (!table)
        return -EBADF;

    spin_lock_irqsave(&task->proc->fd_lock, &irq);
    fd = fd_slot_alloc_locked(task->proc);
    if (fd < 0)
    {
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        return -EMFILE;
    }

    rc = object_handle_insert_granted(table, object, granted_access, &handle);
    if (rc != OBJ_OK)
    {
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        return errno_from_object(rc);
    }

    task->proc->fd_map[fd] = handle;
    fd_flags_clear_locked(task->proc, fd);
    spin_unlock_irqrestore(&task->proc->fd_lock, irq);
    return fd;
}

int fd_install_handle(handle_t handle)
{
    task_t *task = task_get_current();
    uint32_t irq;
    int fd;

    if (!task || !task->proc || handle == OBJECT_HANDLE_INVALID)
        return -EBADF;

    spin_lock_irqsave(&task->proc->fd_lock, &irq);
    fd = fd_slot_alloc_locked(task->proc);
    if (fd < 0)
    {
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        return -EMFILE;
    }

    task->proc->fd_map[fd] = handle;
    fd_flags_clear_locked(task->proc, fd);
    spin_unlock_irqrestore(&task->proc->fd_lock, irq);
    return fd;
}

int fd_open_object_at(object_header_t *dir, const char *name, uint32_t access)
{
    task_t *task = task_get_current();
    object_handle_table_t *table;
    handle_t handle = OBJECT_HANDLE_INVALID;
    uint32_t granted = 0;
    uint32_t irq;
    int fd;
    int rc;

    if (!dir || !name || !task || !task->proc)
        return -EBADF;
    if (access == 0)
        return -EACCES;

    table = task_handle_table();
    if (!table)
        return -EBADF;

    spin_lock_irqsave(&task->proc->fd_lock, &irq);
    fd = fd_slot_alloc_locked(task->proc);
    if (fd < 0)
    {
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        return -EMFILE;
    }

    rc = object_open(dir, name, access, task->proc->uid, table,
                     &handle, &granted);
    if (rc != OBJ_OK)
    {
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        return errno_from_object(rc);
    }

    task->proc->fd_map[fd] = handle;
    fd_flags_clear_locked(task->proc, fd);
    spin_unlock_irqrestore(&task->proc->fd_lock, irq);
    (void)granted;
    return fd;
}

/* Install @object at exactly @fd if that slot is free (console setup). */
static int fd_install_at(task_t *task, int fd, object_header_t *object,
                         uint32_t granted_access)
{
    object_handle_table_t *table = task_handle_table();
    handle_t handle;
    uint32_t irq;
    int rc;

    if (!table || !task->proc || !fd_in_range(fd))
        return 0;

    spin_lock_irqsave(&task->proc->fd_lock, &irq);
    if (task->proc->fd_map[fd] != OBJECT_HANDLE_INVALID)
    {
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        return 0;
    }

    object_reference(object);
    rc = object_handle_insert_granted(table, object, granted_access, &handle);
    if (rc != OBJ_OK)
    {
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        object_dereference(object);
        return -1;
    }

    task->proc->fd_map[fd] = handle;
    fd_flags_clear_locked(task->proc, fd);
    spin_unlock_irqrestore(&task->proc->fd_lock, irq);
    return 0;
}

void fd_install_console_std(void)
{
    task_t *task = task_get_current();
    object_security_t security;
    object_header_t *object;

    if (!task)
        return;
    if (task->proc->fd_map[0] != OBJECT_HANDLE_INVALID &&
        task->proc->fd_map[1] != OBJECT_HANDLE_INVALID &&
        task->proc->fd_map[2] != OBJECT_HANDLE_INVALID)
        return;

    security.owner_id = task->proc->uid;
    security.mode = OBJECT_ACCESS_ALL;

    object = object_create(console_object_type(), 0, &security);
    if (!object)
        return;

    fd_install_at(task, 0, object, OBJECT_ACCESS_READ);
    fd_install_at(task, 1, object, OBJECT_ACCESS_WRITE);
    fd_install_at(task, 2, object, OBJECT_ACCESS_WRITE);

    /* The creation reference; installed handles hold their own. */
    object_dereference(object);
}

/*
 * Resolve a path argument against the caller's working directory
 * (task A2).  Every path-taking entry point below goes through this, so
 * relative paths work uniformly for open, stat, unlink and mkdir.  An
 * empty path is -ENOENT and an over-long one is -ENAMETOOLONG (the VFS
 * statuses are translated at this boundary like everywhere else).
 */
static int fd_resolve_path(const char *path, char *out, size_t cap)
{
    int rc;

    if (!path)
        return -EINVAL;
    rc = vfs_path_from_cwd(path, out, cap);
    return rc == VFS_OK ? 0 : errno_from_vfs(rc);
}

int fd_open(const char *path, uint32_t flags)
{
    task_t *current;
    vfs_file_t *file = NULL;
    object_header_t *object;
    vfs_file_body_t *body;
    object_security_t security;
    char resolved[VFS_PATH_MAX];
    uint32_t access = 0;
    int fd;
    int rc;

    if (!path || flags == 0)
        return -EINVAL;

    rc = fd_resolve_path(path, resolved, sizeof(resolved));
    if (rc < 0)
        return rc;

    rc = vfs_open(resolved, flags, &file);
    if (rc != VFS_OK)
        return errno_from_vfs(rc);

    /*
     * The handle is private to the opener: it is owned by the current
     * uid and grants OBJECT_ACCESS_ALL, while the actual I/O access is
     * bounded by the fd access mask computed below.  The object manager
     * still computes the grant once, at insert time.
     */
    current = task_get_current();
    security.owner_id = current && current->proc ? current->proc->uid : 0;
    security.mode = OBJECT_ACCESS_ALL;

    object = object_create(&vfs_file_object_type, sizeof(vfs_file_body_t),
                           &security);
    if (!object)
    {
        vfs_close(file);
        return -ENOMEM;
    }

    body = object_body(object);
    body->file = file;

    /*
     * The handle access mask mirrors the open mode: READ for RDONLY and
     * RDWR, WRITE for WRONLY and RDWR (VFS_O_RDWR is both bits).
     */
    if (file->flags & VFS_O_RDONLY)
        access |= OBJECT_ACCESS_READ;
    if (file->flags & VFS_O_WRONLY)
        access |= OBJECT_ACCESS_WRITE;

    fd = fd_install_object(object, access);
    if (fd < 0)
    {
        /*
         * The fd table owns nothing on failure; drop our reference.  The
         * destroy callback closes the vfs_file_t, so nothing leaks.
         */
        object_dereference(object);
        return fd;
    }

    return fd;
}

/*
 * Read/write dispatch on the object type: a vfs_file goes to the VFS, a
 * pipe end to the pipe (which may block), a console to the console object,
 * an endpoint to message IPC (kernel/ipc.h documents the message layout),
 * anything else is not readable or writable through a descriptor.
 */
int fd_read(int fd, void *buf, size_t len, size_t *done)
{
    object_header_t *object;
    vfs_file_body_t *body;
    int rc;

    if (done)
        *done = 0;
    if (!buf || !done)
        return -EINVAL;

    object = fd_get_object(fd, OBJECT_ACCESS_READ);
    if (!object)
        return -EBADF;

    if (object->type == pipe_object_type())
    {
        rc = pipe_read(object, buf, len, fd_nonblock_get(fd), done);
        object_dereference(object);
        return rc;
    }

    if (object->type == console_object_type())
    {
        rc = console_object_read(object, buf, len, done);
        object_dereference(object);
        return rc;
    }

    if (object->type == endpoint_object_type())
    {
        object_dereference(object);
        return ipc_endpoint_read(fd, buf, len, done);
    }

    if (object->type != &vfs_file_object_type)
    {
        object_dereference(object);
        return -EBADF;
    }

    body = object_body(object);
    if (!body || !body->file)
    {
        object_dereference(object);
        return -EBADF;
    }

    rc = vfs_read(body->file, buf, len, done);
    object_dereference(object);
    return rc == VFS_OK ? 0 : errno_from_vfs(rc);
}

int fd_write(int fd, const void *buf, size_t len, size_t *done)
{
    object_header_t *object;
    vfs_file_body_t *body;
    int rc;

    if (done)
        *done = 0;
    if (!buf || !done)
        return -EINVAL;

    object = fd_get_object(fd, OBJECT_ACCESS_WRITE);
    if (!object)
        return -EBADF;

    if (object->type == pipe_object_type())
    {
        rc = pipe_write(object, buf, len, fd_nonblock_get(fd), done);
        object_dereference(object);
        return rc;
    }

    if (object->type == console_object_type())
    {
        rc = console_object_write(object, buf, len, done);
        object_dereference(object);
        return rc;
    }

    if (object->type == endpoint_object_type())
    {
        object_dereference(object);
        return ipc_endpoint_write(fd, buf, len, done);
    }

    if (object->type != &vfs_file_object_type)
    {
        object_dereference(object);
        return -EBADF;
    }

    body = object_body(object);
    if (!body || !body->file)
    {
        object_dereference(object);
        return -EBADF;
    }

    rc = vfs_write(body->file, buf, len, done);
    object_dereference(object);
    return rc == VFS_OK ? 0 : errno_from_vfs(rc);
}

int fd_close(int fd)
{
    task_t *task = task_get_current();
    object_header_t *object = NULL;
    uint32_t granted = 0;
    handle_t handle;
    uint32_t irq;
    int rc;

    if (!task || !task->proc || !fd_in_range(fd))
        return -EBADF;

    spin_lock_irqsave(&task->proc->fd_lock, &irq);
    handle = task->proc->fd_map[fd];
    if (handle == OBJECT_HANDLE_INVALID || !task->proc->objects)
    {
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        return -EBADF;
    }

    /*
     * Detach the handle under fd_lock, then run type->handle_remove and
     * object_dereference OUTSIDE fd_lock so fd_lock remains a leaf lock.
     */
    rc = object_close_detach(task->proc->objects, handle, &object, &granted);
    if (rc == OBJ_OK)
    {
        task->proc->fd_map[fd] = OBJECT_HANDLE_INVALID;
        fd_flags_clear_locked(task->proc, fd);
    }
    spin_unlock_irqrestore(&task->proc->fd_lock, irq);

    if (rc == OBJ_OK)
        object_close_finish(object, granted);

    return errno_from_object(rc);
}

int fd_readdir(int fd, char *name, size_t cap)
{
    object_header_t *object = NULL;
    vfs_file_body_t *body;
    uint32_t ino = 0;
    int rc;

    if (!name || cap == 0)
        return -EINVAL;

    body = fd_body_ref(fd, OBJECT_ACCESS_READ, &object);
    if (!body)
        return -EBADF;

    rc = vfs_readdir(body->file, name, cap, &ino);
    object_dereference(object);
    /* End of directory is VFS_ERR_NOT_FOUND, i.e. -ENOENT. */
    return rc == VFS_OK ? 0 : errno_from_vfs(rc);
}

int fd_stat_path(const char *path, struct mupix_stat *out)
{
    vfs_inode_t *inode = NULL;
    vfs_stat_t st;
    char resolved[VFS_PATH_MAX];
    int rc;

    if (!path || !out)
        return -EINVAL;

    rc = fd_resolve_path(path, resolved, sizeof(resolved));
    if (rc < 0)
        return rc;

    rc = vfs_lookup(resolved, &inode);
    if (rc != VFS_OK)
        return errno_from_vfs(rc);

    rc = vfs_stat(inode, &st);
    vfs_inode_dereference(inode);
    if (rc != VFS_OK)
        return errno_from_vfs(rc);

    out->ino = st.ino;
    out->type = (st.type == VFS_DIR) ? MUPIX_S_IFDIR : MUPIX_S_IFREG;
    out->size = st.size;
    out->mode = st.mode;
    out->nlink = st.nlink;
    return 0;
}

int fd_unlink_path(const char *path)
{
    char resolved[VFS_PATH_MAX];
    int rc;

    rc = fd_resolve_path(path, resolved, sizeof(resolved));
    if (rc < 0)
        return rc;
    return errno_from_vfs(vfs_unlink(resolved));
}

int fd_mkdir_path(const char *path)
{
    char resolved[VFS_PATH_MAX];
    int rc;

    rc = fd_resolve_path(path, resolved, sizeof(resolved));
    if (rc < 0)
        return rc;
    return errno_from_vfs(vfs_mkdir(resolved, 0777u));
}

int fd_fchdir(int fd)
{
    object_header_t *object = NULL;
    vfs_file_body_t *body = fd_body_ref(fd, 0, &object);
    int rc;

    if (!body)
        return -EBADF;
    rc = (body->file->inode->type != VFS_DIR) ? -ENOTDIR : -ENOTSUP;
    object_dereference(object);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Descriptor operations added for POSIX userland (task A1)           */
/* ------------------------------------------------------------------ */

int fd_lseek(int fd, int offset, int whence)
{
    object_header_t *object = fd_get_object(fd, 0);
    vfs_file_body_t *body;
    vfs_file_t *file;
    uint32_t irq;
    int64_t base;
    int64_t newpos;

    if (!object)
        return -EBADF;

    /* Not a file: pipes, consoles and endpoints are not seekable. */
    if (object->type != &vfs_file_object_type)
    {
        object_dereference(object);
        return -ESPIPE;
    }

    body = object_body(object);
    if (!body || !body->file)
    {
        object_dereference(object);
        return -EBADF;
    }
    file = body->file;

    /*
     * file -> inode is the documented lock order: hold the file lock so
     * the offset update is atomic against every other handle sharing this
     * open file, and take the inode lock only to read the size.
     */
    spin_lock_irqsave(&file->lock, &irq);

    switch (whence)
    {
    case FD_SEEK_SET:
        base = 0;
        break;
    case FD_SEEK_CUR:
        base = (int64_t)file->pos;
        break;
    case FD_SEEK_END:
    {
        uint32_t inode_irq;

        spin_lock_irqsave(&file->inode->lock, &inode_irq);
        base = (int64_t)file->inode->size;
        spin_unlock_irqrestore(&file->inode->lock, inode_irq);
        break;
    }
    default:
        spin_unlock_irqrestore(&file->lock, irq);
        object_dereference(object);
        return -EINVAL;
    }

    newpos = base + (int64_t)offset;

    {
        uint32_t inode_irq;
        int64_t cur_size;

        spin_lock_irqsave(&file->inode->lock, &inode_irq);
        cur_size = (int64_t)file->inode->size;
        spin_unlock_irqrestore(&file->inode->lock, inode_irq);

        if (newpos < 0 || newpos > cur_size)
        {
            spin_unlock_irqrestore(&file->lock, irq);
            object_dereference(object);
            return -EINVAL;
        }
    }

    file->pos = (uint32_t)newpos;
    spin_unlock_irqrestore(&file->lock, irq);
    object_dereference(object);
    return (int)newpos;
}

int fd_fstat(int fd, struct mupix_stat *out)
{
    object_header_t *object;
    vfs_file_body_t *body;
    vfs_stat_t st;
    int rc;

    if (!out)
        return -EINVAL;
    object = fd_get_object(fd, 0);
    if (!object || object->type != &vfs_file_object_type)
    {
        object_dereference(object);
        return -EBADF;
    }

    body = object_body(object);
    if (!body || !body->file)
    {
        object_dereference(object);
        return -EBADF;
    }

    /* vfs_stat takes the inode lock for the size read. */
    rc = vfs_stat(body->file->inode, &st);
    object_dereference(object);
    if (rc != VFS_OK)
        return errno_from_vfs(rc);

    out->ino = st.ino;
    out->type = (st.type == VFS_DIR) ? MUPIX_S_IFDIR : MUPIX_S_IFREG;
    out->size = st.size;
    out->mode = st.mode;
    out->nlink = st.nlink;
    return 0;
}

int fd_dup(int fd)
{
    task_t *task = task_get_current();
    object_handle_table_t *table;
    handle_t new_handle;
    uint32_t irq;
    int newfd;
    int rc;

    if (!task || !task->proc || !fd_in_range(fd))
        return -EBADF;

    spin_lock_irqsave(&task->proc->fd_lock, &irq);
    table = task->proc->objects;
    if (!table || task->proc->fd_map[fd] == OBJECT_HANDLE_INVALID)
    {
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        return -EBADF;
    }

    newfd = fd_slot_alloc_locked(task->proc);
    if (newfd < 0)
    {
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        return -EMFILE;
    }

    rc = object_handle_dup(table, task->proc->fd_map[fd], &new_handle);
    if (rc != OBJ_OK)
    {
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        return errno_from_object(rc);
    }

    task->proc->fd_map[newfd] = new_handle;
    /* Like POSIX dup(): FD_CLOEXEC is cleared, O_NONBLOCK is shared. */
    fd_cloexec_set_locked(task->proc, newfd, 0);
    fd_nonblock_set_locked(task->proc, newfd,
                           fd_nonblock_get_locked(task->proc, fd));
    spin_unlock_irqrestore(&task->proc->fd_lock, irq);
    return newfd;
}

int fd_dup2(int oldfd, int newfd)
{
    task_t *task = task_get_current();
    object_handle_table_t *table;
    object_header_t *old_obj = NULL;
    uint32_t old_granted = 0;
    handle_t new_handle;
    uint32_t irq;
    int rc;

    if (!task || !task->proc || !fd_in_range(oldfd) || !fd_in_range(newfd))
        return -EBADF;

    spin_lock_irqsave(&task->proc->fd_lock, &irq);
    table = task->proc->objects;
    if (!table || task->proc->fd_map[oldfd] == OBJECT_HANDLE_INVALID)
    {
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        return -EBADF;
    }

    /* dup2(fd, fd): a no-op that keeps FD_CLOEXEC as it is. */
    if (oldfd == newfd)
    {
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        return newfd;
    }

    /* Detach any occupant of newfd atomically before duplicating. */
    if (task->proc->fd_map[newfd] != OBJECT_HANDLE_INVALID)
    {
        rc = object_close_detach(table, task->proc->fd_map[newfd],
                                 &old_obj, &old_granted);
        if (rc != OBJ_OK)
        {
            spin_unlock_irqrestore(&task->proc->fd_lock, irq);
            return errno_from_object(rc);
        }
        task->proc->fd_map[newfd] = OBJECT_HANDLE_INVALID;
        fd_flags_clear_locked(task->proc, newfd);
    }

    rc = object_handle_dup(table, task->proc->fd_map[oldfd], &new_handle);
    if (rc != OBJ_OK)
    {
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        if (old_obj)
            object_close_finish(old_obj, old_granted);
        return errno_from_object(rc);
    }

    task->proc->fd_map[newfd] = new_handle;
    fd_cloexec_set_locked(task->proc, newfd, 0);
    fd_nonblock_set_locked(task->proc, newfd,
                           fd_nonblock_get_locked(task->proc, oldfd));
    spin_unlock_irqrestore(&task->proc->fd_lock, irq);

    if (old_obj)
        object_close_finish(old_obj, old_granted);
    return newfd;
}

int fd_dup3(int oldfd, int newfd, int flags)
{
    task_t *task = task_get_current();
    object_handle_table_t *table;
    object_header_t *old_obj = NULL;
    uint32_t old_granted = 0;
    handle_t new_handle;
    uint32_t irq;
    int rc;

    if (!task || !task->proc || !fd_in_range(oldfd) || !fd_in_range(newfd))
        return -EBADF;
    if (flags & ~FD_O_CLOEXEC)
        return -EINVAL;
    if (oldfd == newfd)
        return -EINVAL;

    spin_lock_irqsave(&task->proc->fd_lock, &irq);
    table = task->proc->objects;
    if (!table || task->proc->fd_map[oldfd] == OBJECT_HANDLE_INVALID)
    {
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        return -EBADF;
    }

    if (task->proc->fd_map[newfd] != OBJECT_HANDLE_INVALID)
    {
        rc = object_close_detach(table, task->proc->fd_map[newfd],
                                 &old_obj, &old_granted);
        if (rc != OBJ_OK)
        {
            spin_unlock_irqrestore(&task->proc->fd_lock, irq);
            return errno_from_object(rc);
        }
        task->proc->fd_map[newfd] = OBJECT_HANDLE_INVALID;
        fd_flags_clear_locked(task->proc, newfd);
    }

    rc = object_handle_dup(table, task->proc->fd_map[oldfd], &new_handle);
    if (rc != OBJ_OK)
    {
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        if (old_obj)
            object_close_finish(old_obj, old_granted);
        return errno_from_object(rc);
    }

    task->proc->fd_map[newfd] = new_handle;
    fd_cloexec_set_locked(task->proc, newfd, (flags & FD_O_CLOEXEC) ? 1 : 0);
    fd_nonblock_set_locked(task->proc, newfd,
                           fd_nonblock_get_locked(task->proc, oldfd));
    spin_unlock_irqrestore(&task->proc->fd_lock, irq);

    if (old_obj)
        object_close_finish(old_obj, old_granted);
    return newfd;
}

int fd_pipe2(int fds[2], int flags)
{
    int rc;

    if (!fds)
        return -EINVAL;
    if (flags & ~(FD_O_CLOEXEC | FD_O_NONBLOCK))
        return -EINVAL;

    rc = pipe_create(fds);
    if (rc < 0)
        return rc;

    for (int i = 0; i < 2; i++)
    {
        if (flags & FD_O_CLOEXEC)
            fd_cloexec_set(fds[i], 1);
        if (flags & FD_O_NONBLOCK)
            fd_nonblock_set(fds[i], 1);
    }
    return 0;
}

/*
 * Linux dirent64 on both architectures (fixed 64-bit fields):
 *
 *   offset 0  uint64_t d_ino
 *   offset 8  int64_t  d_off   (opaque cookie: the next entry index)
 *   offset 16 uint16_t d_reclen
 *   offset 18 uint8_t  d_type   (DT_UNKNOWN: the VFS readdir gives only a
 *                               name and an inode number, not a type)
 *   offset 19 char     d_name[] (NUL-terminated, padded to d_reclen)
 */
struct linux_dirent64
{
    uint64_t d_ino;
    int64_t d_off;
    uint16_t d_reclen;
    uint8_t d_type;
    char d_name[];
} __attribute__((packed));

/* The in-tree stddef.h has no offsetof(); clang provides this builtin. */
#define DIRENT64_NAME_OFFSET \
    ((uint16_t)__builtin_offsetof(struct linux_dirent64, d_name))
#define DT_UNKNOWN 0u

int fd_getdents64(int fd, void *buf, size_t len)
{
    object_header_t *object;
    vfs_file_body_t *body;
    vfs_file_t *file;
    uint8_t *out = (uint8_t *)buf;
    size_t written = 0;
    char name[VFS_NAME_MAX + 1];

    if (!buf)
        return -EINVAL;
    object = fd_get_object(fd, OBJECT_ACCESS_READ);
    if (!object || object->type != &vfs_file_object_type)
    {
        object_dereference(object);
        return -ENOTDIR;
    }

    body = object_body(object);
    if (!body || !body->file)
    {
        object_dereference(object);
        return -EBADF;
    }
    file = body->file;

    if (file->inode->type != VFS_DIR)
    {
        object_dereference(object);
        return -ENOTDIR;
    }

    for (;;)
    {
        uint32_t ino = 0;
        uint32_t next_off;
        size_t name_len;
        uint16_t reclen;
        uint32_t irq;
        int rc = vfs_readdir(file, name, sizeof(name), &ino);

        if (rc == VFS_ERR_NOT_FOUND)
            break; /* end of directory */
        if (rc != VFS_OK)
        {
            object_dereference(object);
            return written > 0 ? (int)written : errno_from_vfs(rc);
        }

        /* file->pos advanced past this entry; it is the d_off cookie. */
        spin_lock_irqsave(&file->lock, &irq);
        next_off = file->pos;
        spin_unlock_irqrestore(&file->lock, irq);

        name_len = strlen(name) + 1;
        reclen = (uint16_t)((DIRENT64_NAME_OFFSET + name_len + 7u) & ~7u);

        if (written + reclen > len)
        {
            /*
             * The record does not fit.  Put the entry back so the next
             * call returns it again (getdents only consumes what it
             * delivers), then stop.
             */
            spin_lock_irqsave(&file->lock, &irq);
            if (file->pos > 0)
                file->pos--;
            spin_unlock_irqrestore(&file->lock, irq);

            if (written == 0)
            {
                object_dereference(object);
                return -EINVAL; /* buffer too small for even one entry */
            }
            break;
        }

        struct linux_dirent64 *rec = (struct linux_dirent64 *)(out + written);

        rec->d_ino = ino;
        rec->d_off = (int64_t)next_off;
        rec->d_reclen = reclen;
        rec->d_type = DT_UNKNOWN;
        memcpy(rec->d_name, name, name_len);
        memset(rec->d_name + name_len, 0, reclen - DIRENT64_NAME_OFFSET -
                                          name_len);
        written += reclen;
    }

    object_dereference(object);
    return (int)written;
}

int fd_fcntl(int fd, int cmd, int arg)
{
    task_t *task = task_get_current();
    object_handle_table_t *table;
    handle_t new_handle;
    uint32_t irq;
    int rc;

    if (!task || !task->proc || !fd_in_range(fd))
        return -EBADF;

    switch (cmd)
    {
    case FD_F_DUPFD:
    case FD_F_DUPFD_CLOEXEC:
    {
        int newfd = -1;

        if (arg < 0 || arg >= FD_MAX)
            return -EINVAL;

        spin_lock_irqsave(&task->proc->fd_lock, &irq);
        table = task->proc->objects;
        if (!table || task->proc->fd_map[fd] == OBJECT_HANDLE_INVALID ||
            !object_from_handle(table, task->proc->fd_map[fd], 0))
        {
            spin_unlock_irqrestore(&task->proc->fd_lock, irq);
            return -EBADF;
        }

        for (int i = arg; i < FD_MAX; i++)
        {
            if (task->proc->fd_map[i] == OBJECT_HANDLE_INVALID)
            {
                newfd = i;
                break;
            }
        }
        if (newfd < 0)
        {
            spin_unlock_irqrestore(&task->proc->fd_lock, irq);
            return -EMFILE;
        }

        rc = object_handle_dup(table, task->proc->fd_map[fd], &new_handle);
        if (rc != OBJ_OK)
        {
            spin_unlock_irqrestore(&task->proc->fd_lock, irq);
            return errno_from_object(rc);
        }

        task->proc->fd_map[newfd] = new_handle;
        fd_cloexec_set_locked(task->proc, newfd, cmd == FD_F_DUPFD_CLOEXEC);
        fd_nonblock_set_locked(task->proc, newfd,
                               fd_nonblock_get_locked(task->proc, fd));
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        return newfd;
    }

    case FD_F_GETFD:
        spin_lock_irqsave(&task->proc->fd_lock, &irq);
        table = task->proc->objects;
        if (!table || task->proc->fd_map[fd] == OBJECT_HANDLE_INVALID ||
            !object_from_handle(table, task->proc->fd_map[fd], 0))
        {
            spin_unlock_irqrestore(&task->proc->fd_lock, irq);
            return -EBADF;
        }
        rc = fd_cloexec_get_locked(task->proc, fd) ? FD_CLOEXEC : 0;
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        return rc;

    case FD_F_SETFD:
        spin_lock_irqsave(&task->proc->fd_lock, &irq);
        table = task->proc->objects;
        if (!table || task->proc->fd_map[fd] == OBJECT_HANDLE_INVALID ||
            !object_from_handle(table, task->proc->fd_map[fd], 0))
        {
            spin_unlock_irqrestore(&task->proc->fd_lock, irq);
            return -EBADF;
        }
        fd_cloexec_set_locked(task->proc, fd, (arg & FD_CLOEXEC) != 0);
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        return 0;

    case FD_F_GETFL:
    {
        object_header_t *object = NULL;
        uint32_t granted = 0;
        int nonblock = 0;
        int fl = 0;

        spin_lock_irqsave(&task->proc->fd_lock, &irq);
        table = task->proc->objects;
        if (!table || task->proc->fd_map[fd] == OBJECT_HANDLE_INVALID ||
            object_handle_lookup(table, task->proc->fd_map[fd], &object,
                                 &granted) != OBJ_OK ||
            !object)
        {
            spin_unlock_irqrestore(&task->proc->fd_lock, irq);
            return -EBADF;
        }
        object_reference(object);
        nonblock = fd_nonblock_get_locked(task->proc, fd);
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);

        if (object->type == &vfs_file_object_type)
        {
            vfs_file_body_t *body = object_body(object);

            if (!body || !body->file)
            {
                object_dereference(object);
                return -EBADF;
            }
            fl = (int)(body->file->flags &
                       (VFS_O_ACCESS_MASK | VFS_O_APPEND));
        }
        else
        {
            if (granted & OBJECT_ACCESS_READ)
                fl |= VFS_O_RDONLY;
            if (granted & OBJECT_ACCESS_WRITE)
                fl |= VFS_O_WRONLY;
        }
        object_dereference(object);

        if (nonblock)
            fl |= FD_O_NONBLOCK;
        return fl;
    }

    case FD_F_SETFL:
        spin_lock_irqsave(&task->proc->fd_lock, &irq);
        table = task->proc->objects;
        if (!table || task->proc->fd_map[fd] == OBJECT_HANDLE_INVALID ||
            !object_from_handle(table, task->proc->fd_map[fd], 0))
        {
            spin_unlock_irqrestore(&task->proc->fd_lock, irq);
            return -EBADF;
        }
        /* Only O_NONBLOCK can change; every other bit is ignored. */
        fd_nonblock_set_locked(task->proc, fd, (arg & FD_O_NONBLOCK) != 0);
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        return 0;

    default:
        return -EINVAL;
    }
}

void fd_close_cloexec(void)
{
    task_t *task = task_get_current();

    if (!task || !task->proc)
        return;

    for (int fd = 0; fd < FD_MAX; fd++)
    {
        const uint64_t bit = (uint64_t)1 << (uint32_t)fd;
        object_header_t *object = NULL;
        uint32_t granted = 0;
        uint32_t irq;
        int detached = 0;

        spin_lock_irqsave(&task->proc->fd_lock, &irq);
        if ((task->proc->fd_cloexec & bit) != 0)
        {
            task->proc->fd_cloexec &= ~bit;
            task->proc->fd_nonblock &= ~bit;
            if (task->proc->objects &&
                task->proc->fd_map[fd] != OBJECT_HANDLE_INVALID)
            {
                if (object_close_detach(task->proc->objects,
                                        task->proc->fd_map[fd],
                                        &object, &granted) == OBJ_OK)
                    detached = 1;
                task->proc->fd_map[fd] = OBJECT_HANDLE_INVALID;
            }
        }
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);

        if (detached)
            object_close_finish(object, granted);
    }
}

int fd_restrict(int fd, uint32_t mask)
{
    task_t *task = task_get_current();
    handle_t handle;
    handle_t new_handle;
    uint32_t irq;
    int newfd;
    int rc;

    if (!task || !task->proc || !fd_in_range(fd))
        return -EBADF;

    spin_lock_irqsave(&task->proc->fd_lock, &irq);
    if (!task->proc->objects || task->proc->fd_map[fd] == OBJECT_HANDLE_INVALID)
    {
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        return -EBADF;
    }

    newfd = fd_slot_alloc_locked(task->proc);
    if (newfd < 0)
    {
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        return -EMFILE;
    }

    handle = task->proc->fd_map[fd];
    rc = object_handle_restrict(task->proc->objects, handle, mask, &new_handle);
    if (rc != OBJ_OK)
    {
        spin_unlock_irqrestore(&task->proc->fd_lock, irq);
        return errno_from_object(rc);
    }

    task->proc->fd_map[newfd] = new_handle;
    fd_flags_clear_locked(task->proc, newfd);
    spin_unlock_irqrestore(&task->proc->fd_lock, irq);
    return newfd;
}

int fd_capability_transfer(struct sched_task *sender, int cap_fd,
                           struct sched_task *receiver, int *out_fd)
{
    object_header_t *object = NULL;
    uint32_t granted = 0;
    handle_t new_handle;
    uint32_t irq;
    int newfd;
    int rc;

    if (!out_fd)
        return -EINVAL;

    /* -1 is "no capability" (any machine-word width). */
    if (cap_fd == -1)
    {
        *out_fd = -1;
        return 0;
    }

    if (!sender || !receiver || !sender->proc || !receiver->proc)
        return -1;
    if (!fd_in_range(cap_fd))
        return -1;

    /*
     * Resolve and pin the object under sender's fd_lock, then release before
     * taking receiver's fd_lock (safe even when sender->proc == receiver->proc).
     */
    spin_lock_irqsave(&sender->proc->fd_lock, &irq);
    if (!sender->proc->objects ||
        sender->proc->fd_map[cap_fd] == OBJECT_HANDLE_INVALID)
    {
        spin_unlock_irqrestore(&sender->proc->fd_lock, irq);
        return -1;
    }
    rc = object_handle_lookup(sender->proc->objects,
                              sender->proc->fd_map[cap_fd],
                              &object, &granted);
    if (rc == OBJ_OK && object)
        object_reference(object);
    spin_unlock_irqrestore(&sender->proc->fd_lock, irq);

    if (rc != OBJ_OK || !object)
        return -1;

    spin_lock_irqsave(&receiver->proc->fd_lock, &irq);
    if (!receiver->proc->objects)
    {
        spin_unlock_irqrestore(&receiver->proc->fd_lock, irq);
        object_dereference(object);
        return -1;
    }

    newfd = fd_slot_alloc_locked(receiver->proc);
    if (newfd < 0)
    {
        spin_unlock_irqrestore(&receiver->proc->fd_lock, irq);
        object_dereference(object);
        return -1;
    }

    /* insert_granted takes ownership of our reference on success. */
    rc = object_handle_insert_granted(receiver->proc->objects, object, granted,
                                      &new_handle);
    if (rc != OBJ_OK)
    {
        spin_unlock_irqrestore(&receiver->proc->fd_lock, irq);
        object_dereference(object);
        return -1;
    }

    receiver->proc->fd_map[newfd] = new_handle;
    fd_flags_clear_locked(receiver->proc, newfd);
    spin_unlock_irqrestore(&receiver->proc->fd_lock, irq);

    *out_fd = newfd;
    return 0;
}
