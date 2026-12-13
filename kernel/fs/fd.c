#include <kernel/fd.h>

#include <kernel/errno_map.h>
#include <kernel/object.h>
#include <kernel/task.h>
#include <kernel/vfs.h>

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

/* Resolve @fd to its body, requiring @access on the handle. */
static vfs_file_body_t *fd_body(int fd, uint32_t access)
{
    object_handle_table_t *table;
    object_header_t *object;
    vfs_file_body_t *body;

    if (fd <= 0)
        return NULL;

    table = task_handle_table();
    if (!table)
        return NULL;

    object = object_from_handle(table, (handle_t)fd, access);
    if (!object || object->type != &vfs_file_object_type)
        return NULL;

    body = object_body(object);
    if (!body || !body->file)
        return NULL;
    return body;
}

int fd_open(const char *path, uint32_t flags)
{
    object_handle_table_t *table;
    task_t *current;
    vfs_file_t *file = NULL;
    object_header_t *object;
    vfs_file_body_t *body;
    object_security_t security;
    uint32_t access = 0;
    handle_t handle;
    int rc;

    if (!path || flags == 0)
        return -EINVAL;

    table = task_handle_table();
    if (!table)
        return -EBADF;

    rc = vfs_open(path, flags, &file);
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

int fd_read(int fd, void *buf, size_t len, size_t *done)
{
    vfs_file_body_t *body;
    int rc;

    if (done)
        *done = 0;
    if (!buf || !done)
        return -EINVAL;

    body = fd_body(fd, OBJECT_ACCESS_READ);
    if (!body)
        return -EBADF;

    rc = vfs_read(body->file, buf, len, done);
    return rc == VFS_OK ? 0 : errno_from_vfs(rc);
}

int fd_write(int fd, const void *buf, size_t len, size_t *done)
{
    vfs_file_body_t *body;
    int rc;

    if (done)
        *done = 0;
    if (!buf || !done)
        return -EINVAL;

    body = fd_body(fd, OBJECT_ACCESS_WRITE);
    if (!body)
        return -EBADF;

    rc = vfs_write(body->file, buf, len, done);
    return rc == VFS_OK ? 0 : errno_from_vfs(rc);
}

int fd_close(int fd)
{
    object_handle_table_t *table;
    object_header_t *object;

    if (fd <= 0)
        return -EBADF;

    table = task_handle_table();
    if (!table)
        return -EBADF;

    /*
     * Every descriptor is an object handle, so close is generic over the
     * type: a vfs_file closes through its destroy callback, an endpoint
     * (kernel/ipc/ipc.c) through its own.  Only a stale/invalid handle is
     * refused, and the resolve below never consumes it.
     */
    object = object_from_handle(table, (handle_t)fd, 0);
    if (!object)
        return -EBADF;

    return errno_from_object(object_close(table, (handle_t)fd));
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
    int rc;

    if (!path || !out)
        return -EINVAL;

    rc = vfs_lookup(path, &inode);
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
    if (!path)
        return -EINVAL;
    return errno_from_vfs(vfs_unlink(path));
}

int fd_mkdir_path(const char *path)
{
    if (!path)
        return -EINVAL;
    return errno_from_vfs(vfs_mkdir(path, 0777u));
}
