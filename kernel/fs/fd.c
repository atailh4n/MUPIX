#include <kernel/fd.h>

#include <kernel/errno_map.h>
#include <kernel/object.h>
#include <kernel/pipe.h>
#include <kernel/sched.h>
#include <kernel/task.h>
#include <kernel/vfs.h>

#include <arch/spinlock.h>
#include <string.h>

/**
 * Descriptor layer: one "vfs_file" object per open descriptor.
 *
 * The object body owns the vfs_file_t.  Its destroy callback is the single
 * place a vfs_file_t is closed, which makes the lifetime exact: the last
 * handle close (or the table destroy at reap) closes the file once, and
 * fork's duplicated handles share the same object without closing it.
 *
 * Errors are returned as NEGATIVE ERRNO (kernel/errno.h): the VFS and
 * object-manager statuses are translated here, at the fd boundary, so the
 * syscall layer can pass them through unchanged.  Success values (a
 * descriptor, a byte count, 0) are unchanged.
 *
 * SMP: a handle table belongs to one process and is only touched by the
 * task that owns it (plus fork/reap, which run in that same parent), so the
 * table needs no lock.  The shared vfs_file_t behind duplicated handles is
 * protected by its own lock in the VFS.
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

/* Per-descriptor status bits live in the task, indexed by handle slot
 * (sched_task_t.fd_cloexec / fd_nonblock).  Slot 0 is never allocated. */
static int fd_slot_ok(int fd)
{
    const uint32_t slot = OBJECT_HANDLE_INDEX((handle_t)fd);

    return slot > 0 && slot < OBJECT_HANDLE_TABLE_CAPACITY;
}

static int fd_cloexec_get(int fd)
{
    task_t *task = task_get_current();

    if (!task || !fd_slot_ok(fd))
        return 0;
    return (int)((task->fd_cloexec >> OBJECT_HANDLE_INDEX((handle_t)fd)) & 1u);
}

static void fd_cloexec_set(int fd, int on)
{
    task_t *task = task_get_current();
    const uint32_t slot = OBJECT_HANDLE_INDEX((handle_t)fd);

    if (!task || !fd_slot_ok(fd))
        return;
    if (on)
        task->fd_cloexec |= (uint64_t)1 << slot;
    else
        task->fd_cloexec &= ~((uint64_t)1 << slot);
}

static int fd_nonblock_get(int fd)
{
    task_t *task = task_get_current();

    if (!task || !fd_slot_ok(fd))
        return 0;
    return (int)((task->fd_nonblock >> OBJECT_HANDLE_INDEX((handle_t)fd)) & 1u);
}

static void fd_nonblock_set(int fd, int on)
{
    task_t *task = task_get_current();
    const uint32_t slot = OBJECT_HANDLE_INDEX((handle_t)fd);

    if (!task || !fd_slot_ok(fd))
        return;
    if (on)
        task->fd_nonblock |= (uint64_t)1 << slot;
    else
        task->fd_nonblock &= ~((uint64_t)1 << slot);
}

/* Drop both status bits of a slot (the descriptor is gone). */
static void fd_slot_flags_clear(int fd)
{
    fd_cloexec_set(fd, 0);
    fd_nonblock_set(fd, 0);
}

/* Resolve @fd to a borrowed object, requiring @access on the handle. */
static object_header_t *fd_object(int fd, uint32_t access)
{
    object_handle_table_t *table;

    if (fd <= 0)
        return NULL;

    table = task_handle_table();
    if (!table)
        return NULL;

    return object_from_handle(table, (handle_t)fd, access);
}

/* Resolve @fd to its VFS file body, requiring @access on the handle. */
static vfs_file_body_t *fd_body(int fd, uint32_t access)
{
    object_header_t *object = fd_object(fd, access);
    vfs_file_body_t *body;

    if (!object || object->type != &vfs_file_object_type)
        return NULL;

    body = object_body(object);
    if (!body || !body->file)
        return NULL;
    return body;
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
    object_handle_table_t *table;
    task_t *current;
    vfs_file_t *file = NULL;
    object_header_t *object;
    vfs_file_body_t *body;
    object_security_t security;
    char resolved[VFS_PATH_MAX];
    uint32_t access = 0;
    handle_t handle;
    int rc;

    if (!path || flags == 0)
        return -EINVAL;

    rc = fd_resolve_path(path, resolved, sizeof(resolved));
    if (rc < 0)
        return rc;

    table = task_handle_table();
    if (!table)
        return -EBADF;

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
    security.owner_id = current ? current->uid : 0;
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

    rc = object_insert_handle(object, access, current ? current->uid : 0,
                              table, &handle, NULL);
    if (rc != OBJ_OK)
    {
        /*
         * The table owns nothing on failure; drop our reference.  The
         * destroy callback closes the vfs_file_t, so nothing leaks.
         */
        object_dereference(object);
        return errno_from_object(rc);
    }

    return (int)handle;
}

/*
 * Read/write dispatch on the object type: a vfs_file goes to the VFS, a
 * pipe end to the pipe (which may block), anything else is not readable or
 * writable through a descriptor.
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

    object = fd_object(fd, OBJECT_ACCESS_READ);
    if (!object)
        return -EBADF;

    if (object->type == pipe_object_type())
        return pipe_read(object, buf, len, fd_nonblock_get(fd), done);

    if (object->type != &vfs_file_object_type)
        return -EBADF;

    body = object_body(object);
    if (!body || !body->file)
        return -EBADF;

    rc = vfs_read(body->file, buf, len, done);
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

    object = fd_object(fd, OBJECT_ACCESS_WRITE);
    if (!object)
        return -EBADF;

    if (object->type == pipe_object_type())
        return pipe_write(object, buf, len, fd_nonblock_get(fd), done);

    if (object->type != &vfs_file_object_type)
        return -EBADF;

    body = object_body(object);
    if (!body || !body->file)
        return -EBADF;

    rc = vfs_write(body->file, buf, len, done);
    return rc == VFS_OK ? 0 : errno_from_vfs(rc);
}

int fd_close(int fd)
{
    object_handle_table_t *table;
    object_header_t *object;
    int rc;

    if (fd <= 0)
        return -EBADF;

    table = task_handle_table();
    if (!table)
        return -EBADF;

    /*
     * Every descriptor is an object handle, so close is generic over the
     * type: a vfs_file closes through its destroy callback, a pipe end
     * through its handle_remove hook, an endpoint (kernel/ipc/ipc.c)
     * through its own.  Only a stale/invalid handle is refused, and the
     * resolve below never consumes it.
     */
    object = object_from_handle(table, (handle_t)fd, 0);
    if (!object)
        return -EBADF;

    rc = object_close(table, (handle_t)fd);
    if (rc == OBJ_OK)
    {
        /* A later handle in this slot starts with clean status bits. */
        fd_slot_flags_clear(fd);
    }

    return errno_from_object(rc);
}

int fd_readdir(int fd, char *name, size_t cap)
{
    vfs_file_body_t *body;
    uint32_t ino = 0;
    int rc;

    if (!name || cap == 0)
        return -EINVAL;

    body = fd_body(fd, OBJECT_ACCESS_READ);
    if (!body)
        return -EBADF;

    rc = vfs_readdir(body->file, name, cap, &ino);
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
    vfs_file_body_t *body = fd_body(fd, 0);

    if (!body)
        return -EBADF;
    if (body->file->inode->type != VFS_DIR)
        return -ENOTDIR;

    /*
     * See fd.h: the VFS keeps no path in an inode and the filesystems
     * have no parent links, so an open directory's path cannot be
     * reconstructed.  chdir() is the supported interface.
     */
    return -ENOTSUP;
}

/* ------------------------------------------------------------------ */
/* Descriptor operations added for POSIX userland (task A1)           */
/* ------------------------------------------------------------------ */

int fd_lseek(int fd, int offset, int whence)
{
    object_header_t *object = fd_object(fd, 0);
    vfs_file_body_t *body;
    vfs_file_t *file;
    uint32_t irq;
    int64_t base;
    int64_t newpos;

    if (!object)
        return -EBADF;

    /* Not a file: pipes and endpoints are not seekable. */
    if (object->type != &vfs_file_object_type)
        return -ESPIPE;

    body = object_body(object);
    if (!body || !body->file)
        return -EBADF;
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
        return -EINVAL;
    }

    newpos = base + (int64_t)offset;

    /*
     * No seeking before the start, and no seeking past the end: the VFS is
     * read-only here, so a position beyond the file could never be
     * backed by data.
     */
    if (newpos < 0 || newpos > (int64_t)file->inode->size)
    {
        spin_unlock_irqrestore(&file->lock, irq);
        return -EINVAL;
    }

    file->pos = (uint32_t)newpos;
    spin_unlock_irqrestore(&file->lock, irq);
    return (int)newpos;
}

int fd_fstat(int fd, struct mupix_stat *out)
{
    object_header_t *object = fd_object(fd, 0);
    vfs_file_body_t *body;
    vfs_stat_t st;
    int rc;

    if (!out)
        return -EINVAL;
    if (!object || object->type != &vfs_file_object_type)
        return -EBADF;

    body = object_body(object);
    if (!body || !body->file)
        return -EBADF;

    /* vfs_stat takes the inode lock for the size read. */
    rc = vfs_stat(body->file->inode, &st);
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
    object_handle_table_t *table = task_handle_table();
    handle_t new_handle;
    int rc;

    if (!table)
        return -EBADF;

    rc = object_handle_dup(table, (handle_t)fd, &new_handle);
    if (rc != OBJ_OK)
        return errno_from_object(rc);

    /* Like POSIX dup(): FD_CLOEXEC is cleared, O_NONBLOCK is shared. */
    fd_cloexec_set((int)new_handle, 0);
    fd_nonblock_set((int)new_handle, fd_nonblock_get(fd));
    return (int)new_handle;
}

int fd_dup2(int oldfd, int newfd)
{
    object_handle_table_t *table = task_handle_table();
    handle_t new_handle;
    int rc;

    if (!table)
        return -EBADF;

    /* The source must be open even for dup2(fd, fd) (POSIX: EBADF). */
    if (!object_from_handle(table, (handle_t)oldfd, 0))
        return -EBADF;

    /* dup2(fd, fd): a no-op that keeps FD_CLOEXEC as it is. */
    if (OBJECT_HANDLE_INDEX((handle_t)oldfd) ==
        OBJECT_HANDLE_INDEX((handle_t)newfd))
        return oldfd;

    rc = object_handle_dup_to(table, (handle_t)oldfd, (handle_t)newfd,
                              &new_handle);
    if (rc != OBJ_OK)
        return errno_from_object(rc);

    fd_cloexec_set((int)new_handle, 0);
    fd_nonblock_set((int)new_handle, fd_nonblock_get(oldfd));
    return (int)new_handle;
}

int fd_dup3(int oldfd, int newfd, int flags)
{
    object_handle_table_t *table = task_handle_table();
    handle_t new_handle;
    int rc;

    if (!table)
        return -EBADF;
    if (flags & ~FD_O_CLOEXEC)
        return -EINVAL;
    if (OBJECT_HANDLE_INDEX((handle_t)oldfd) ==
        OBJECT_HANDLE_INDEX((handle_t)newfd))
        return -EINVAL;

    rc = object_handle_dup_to(table, (handle_t)oldfd, (handle_t)newfd,
                              &new_handle);
    if (rc != OBJ_OK)
        return errno_from_object(rc);

    fd_cloexec_set((int)new_handle, (flags & FD_O_CLOEXEC) ? 1 : 0);
    fd_nonblock_set((int)new_handle, fd_nonblock_get(oldfd));
    return (int)new_handle;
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
    object_header_t *object = fd_object(fd, OBJECT_ACCESS_READ);
    vfs_file_body_t *body;
    vfs_file_t *file;
    uint8_t *out = (uint8_t *)buf;
    size_t written = 0;
    char name[VFS_NAME_MAX + 1];

    if (!buf)
        return -EINVAL;
    if (!object || object->type != &vfs_file_object_type)
        return -ENOTDIR;

    body = object_body(object);
    if (!body || !body->file)
        return -EBADF;
    file = body->file;

    if (file->inode->type != VFS_DIR)
        return -ENOTDIR;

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
            return written > 0 ? (int)written : errno_from_vfs(rc);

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
                return -EINVAL; /* buffer too small for even one entry */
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

    return (int)written;
}

int fd_fcntl(int fd, int cmd, int arg)
{
    object_handle_table_t *table = task_handle_table();
    object_header_t *object;
    handle_t new_handle;
    int rc;

    if (!table)
        return -EBADF;

    switch (cmd)
    {
    case FD_F_DUPFD:
    case FD_F_DUPFD_CLOEXEC:
    {
        if (arg < 0 || (uint32_t)arg >= OBJECT_HANDLE_TABLE_CAPACITY)
            return -EINVAL;

        object = object_from_handle(table, (handle_t)fd, 0);
        if (!object)
            return -EBADF;

        rc = object_handle_dup_from(table, (handle_t)fd, (uint32_t)arg,
                                    &new_handle);
        if (rc != OBJ_OK)
            return errno_from_object(rc);

        fd_cloexec_set((int)new_handle, cmd == FD_F_DUPFD_CLOEXEC);
        fd_nonblock_set((int)new_handle, fd_nonblock_get(fd));
        return (int)new_handle;
    }

    case FD_F_GETFD:
        if (!fd_object(fd, 0))
            return -EBADF;
        return fd_cloexec_get(fd) ? FD_CLOEXEC : 0;

    case FD_F_SETFD:
        if (!fd_object(fd, 0))
            return -EBADF;
        fd_cloexec_set(fd, (arg & FD_CLOEXEC) != 0);
        return 0;

    case FD_F_GETFL:
    {
        int fl = 0;

        object = fd_object(fd, 0);
        if (!object)
            return -EBADF;

        if (object->type == &vfs_file_object_type)
        {
            vfs_file_body_t *body = object_body(object);

            if (!body || !body->file)
                return -EBADF;
            fl = (int)(body->file->flags &
                       (VFS_O_ACCESS_MASK | VFS_O_APPEND));
        }
        else
        {
            uint32_t granted = 0;

            if (object_handle_lookup(table, (handle_t)fd, NULL,
                                     &granted) != OBJ_OK)
                return -EBADF;
            if (granted & OBJECT_ACCESS_READ)
                fl |= VFS_O_RDONLY;
            if (granted & OBJECT_ACCESS_WRITE)
                fl |= VFS_O_WRONLY;
        }

        if (fd_nonblock_get(fd))
            fl |= FD_O_NONBLOCK;
        return fl;
    }

    case FD_F_SETFL:
        if (!fd_object(fd, 0))
            return -EBADF;
        /* Only O_NONBLOCK can change; every other bit is ignored. */
        fd_nonblock_set(fd, (arg & FD_O_NONBLOCK) != 0);
        return 0;

    default:
        return -EINVAL;
    }
}

void fd_close_cloexec(void)
{
    task_t *task = task_get_current();
    object_handle_table_t *table = task ? task->objects : NULL;

    if (!task || !table)
        return;

    for (uint32_t slot = 1; slot < OBJECT_HANDLE_TABLE_CAPACITY; slot++)
    {
        const uint64_t bit = (uint64_t)1 << slot;
        handle_t handle;

        if ((task->fd_cloexec & bit) == 0)
            continue;

        /*
         * Clear the flags first: the close below can run a type hook (the
         * pipe wakes peers) and must not re-enter this scan.
         */
        task->fd_cloexec &= ~bit;
        task->fd_nonblock &= ~bit;

        if (!table->slots[slot].object)
            continue;

        handle = ((handle_t)(table->slots[slot].generation & 0xFFFFu) << 16) |
                 slot;
        object_close(table, handle);
    }
}
