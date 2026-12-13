#include <kernel/vfs.h>

#include <kernel/kmalloc.h>
#include <string.h>

/**
 * VFS core: mount table, lexical path normalization, mount traversal and
 * reference counting.  No filesystem policy lives here; everything below
 * an inode is delegated to the inode operations.
 *
 * The only allocations made here are the superblock (at mount) and the
 * open-file handle (at open).  Inode structs are allocated by the
 * filesystems and freed here at the final dereference (see vfs.h).
 */

static vfs_super_t *mount_list = NULL;

/* One normalized path component. */
typedef struct vfs_component {
    char name[VFS_NAME_MAX + 1];
} vfs_component_t;

int vfs_init(void)
{
    mount_list = NULL;
    return VFS_OK;
}

/* ------------------------------------------------------------------ */
/* Paths                                                              */
/* ------------------------------------------------------------------ */

/*
 * Split @path into normalized components and rebuild the canonical path
 * ("/", "/a", "/a/b").  Returns VFS_OK or VFS_ERR_NAME / VFS_ERR_TOO_DEEP.
 */
static int path_normalize(const char *path, vfs_component_t *comps,
                          uint32_t *out_count, char *normalized,
                          size_t normalized_cap)
{
    uint32_t count = 0;
    size_t pos = 0;
    size_t len;

    if (!path || !comps || !out_count || !normalized || normalized_cap == 0)
        return VFS_ERR_INVALID;

    len = strlen(path);
    if (len >= VFS_PATH_MAX)
        return VFS_ERR_NAME;

    while (path[pos] != '\0')
    {
        char name[VFS_NAME_MAX + 1];
        size_t n = 0;

        while (path[pos] == '/')
            pos++;
        if (path[pos] == '\0')
            break;

        while (path[pos] != '\0' && path[pos] != '/')
        {
            if (n >= VFS_NAME_MAX)
                return VFS_ERR_NAME;
            name[n++] = path[pos++];
        }
        name[n] = '\0';

        if (strcmp(name, ".") == 0)
            continue;
        if (strcmp(name, "..") == 0)
        {
            if (count > 0)
                count--;
            continue;
        }

        if (count >= VFS_MAX_DEPTH)
            return VFS_ERR_TOO_DEEP;

        memcpy(comps[count].name, name, n + 1);
        count++;
    }

    /* Rebuild the canonical form. */
    if (count == 0)
    {
        if (normalized_cap < 2)
            return VFS_ERR_NAME;
        normalized[0] = '/';
        normalized[1] = '\0';
    }
    else
    {
        size_t out = 0;

        for (uint32_t i = 0; i < count; i++)
        {
            size_t clen = strlen(comps[i].name);

            if (out + 1 + clen + 1 > normalized_cap)
                return VFS_ERR_NAME;
            normalized[out++] = '/';
            memcpy(normalized + out, comps[i].name, clen);
            out += clen;
        }
        normalized[out] = '\0';
    }

    *out_count = count;
    return VFS_OK;
}

/* Build the parent path of a normalized component list ("/" when count == 1). */
static int path_parent(const vfs_component_t *comps, uint32_t count,
                       char *out, size_t cap)
{
    size_t pos = 0;

    if (count <= 1)
    {
        if (cap < 2)
            return VFS_ERR_NAME;
        out[0] = '/';
        out[1] = '\0';
        return VFS_OK;
    }

    for (uint32_t i = 0; i + 1 < count; i++)
    {
        size_t clen = strlen(comps[i].name);

        if (pos + 1 + clen + 1 > cap)
            return VFS_ERR_NAME;
        out[pos++] = '/';
        memcpy(out + pos, comps[i].name, clen);
        pos += clen;
    }
    out[pos] = '\0';
    return VFS_OK;
}

/* ------------------------------------------------------------------ */
/* References                                                         */
/* ------------------------------------------------------------------ */

void vfs_inode_reference(vfs_inode_t *inode)
{
    if (inode)
        inode->refcount++;
}

void vfs_inode_dereference(vfs_inode_t *inode)
{
    vfs_super_t *sb;

    if (!inode || inode->refcount == 0)
        return;
    if (--inode->refcount != 0)
        return;

    sb = inode->sb;
    if (sb && sb->ops && sb->ops->destroy_inode)
        sb->ops->destroy_inode(inode);
    kfree(inode);
}

/* ------------------------------------------------------------------ */
/* Mount table                                                        */
/* ------------------------------------------------------------------ */

static vfs_super_t *mount_find(const char *path)
{
    for (vfs_super_t *sb = mount_list; sb; sb = sb->next)
        if (strcmp(sb->mount_path, path) == 0)
            return sb;
    return NULL;
}

static vfs_super_t *mount_find_or_null(const char *path)
{
    return path ? mount_find(path) : NULL;
}

int vfs_mount(const char *path, const vfs_fs_type_t *type,
              block_device_t *dev)
{
    vfs_component_t comps[VFS_MAX_DEPTH];
    char normalized[VFS_PATH_MAX];
    uint32_t count = 0;
    vfs_super_t *sb;
    int rc;

    if (!path || !type || !type->mount)
        return VFS_ERR_INVALID;

    rc = path_normalize(path, comps, &count, normalized, sizeof(normalized));
    if (rc != VFS_OK)
        return rc;

    if (mount_find(normalized))
        return VFS_ERR_EXISTS;

    if (strcmp(normalized, "/") == 0)
    {
        /* "/" is the root mount and must be the first one. */
        if (mount_list)
            return VFS_ERR_EXISTS;
    }
    else
    {
        char parent[VFS_PATH_MAX];
        vfs_inode_t *dir = NULL;

        if (!mount_find("/"))
            return VFS_ERR_NO_MOUNT;

        rc = path_parent(comps, count, parent, sizeof(parent));
        if (rc != VFS_OK)
            return rc;

        rc = vfs_lookup(parent, &dir);
        if (rc != VFS_OK)
            return rc;
        if (dir->type != VFS_DIR)
        {
            vfs_inode_dereference(dir);
            return VFS_ERR_NOT_DIR;
        }
        vfs_inode_dereference(dir);
    }

    sb = kmalloc(sizeof(*sb));
    if (!sb)
        return VFS_ERR_NO_MEMORY;
    memset(sb, 0, sizeof(*sb));
    sb->type = type;
    sb->dev = dev;
    strcpy(sb->mount_path, normalized);

    rc = type->mount(sb, dev);
    if (rc != VFS_OK)
    {
        kfree(sb);
        return rc;
    }
    if (!sb->root)
    {
        kfree(sb);
        return VFS_ERR_INVALID;
    }

    sb->next = mount_list;
    mount_list = sb;
    return VFS_OK;
}

int vfs_umount(const char *path)
{
    vfs_component_t comps[VFS_MAX_DEPTH];
    char normalized[VFS_PATH_MAX];
    uint32_t count = 0;
    vfs_super_t *sb;
    vfs_super_t **link;
    vfs_inode_t *root;
    int rc;

    if (!path)
        return VFS_ERR_INVALID;

    rc = path_normalize(path, comps, &count, normalized, sizeof(normalized));
    if (rc != VFS_OK)
        return rc;

    for (link = &mount_list; *link; link = &(*link)->next)
        if (strcmp((*link)->mount_path, normalized) == 0)
            break;
    sb = *link;
    if (!sb)
        return VFS_ERR_NO_MOUNT;

    if (sb->open_files > 0)
        return VFS_ERR_BUSY;
    if (sb->root && sb->root->refcount > 1)
        return VFS_ERR_BUSY;

    *link = sb->next;
    root = sb->root;
    sb->root = NULL;

    /* Release the mount's root reference, then the superblock itself. */
    vfs_inode_dereference(root);
    if (sb->ops && sb->ops->destroy_super)
        sb->ops->destroy_super(sb);
    kfree(sb);
    return VFS_OK;
}

/* ------------------------------------------------------------------ */
/* Lookup                                                             */
/* ------------------------------------------------------------------ */

int vfs_lookup(const char *path, vfs_inode_t **out)
{
    vfs_component_t comps[VFS_MAX_DEPTH];
    char normalized[VFS_PATH_MAX];
    char accum[VFS_PATH_MAX];
    uint32_t count = 0;
    vfs_super_t *root_mount;
    vfs_inode_t *current;
    int rc;

    if (!path || !out)
        return VFS_ERR_INVALID;

    rc = path_normalize(path, comps, &count, normalized, sizeof(normalized));
    if (rc != VFS_OK)
        return rc;

    root_mount = mount_find("/");
    if (!root_mount || !root_mount->root)
        return VFS_ERR_NO_MOUNT;

    current = root_mount->root;
    vfs_inode_reference(current);

    accum[0] = '\0';
    for (uint32_t i = 0; i < count; i++)
    {
        vfs_super_t *mounted;
        vfs_inode_t *next = NULL;
        size_t used = strlen(accum);

        /* Accumulate "/component" (or just "/component" from empty). */
        if (used + 1 + strlen(comps[i].name) + 1 > sizeof(accum))
        {
            vfs_inode_dereference(current);
            return VFS_ERR_NAME;
        }
        accum[used++] = '/';
        strcpy(accum + used, comps[i].name);

        /*
         * A mounted filesystem at this accumulated path takes over
         * before the parent filesystem is asked for the component: a
         * mount point need not exist as an entry yet.
         */
        mounted = mount_find_or_null(accum);
        if (mounted && mounted->root)
        {
            vfs_inode_reference(mounted->root);
            vfs_inode_dereference(current);
            current = mounted->root;
            continue;
        }

        if (current->type != VFS_DIR)
        {
            vfs_inode_dereference(current);
            return VFS_ERR_NOT_DIR;
        }
        if (!current->ops || !current->ops->lookup)
        {
            vfs_inode_dereference(current);
            return VFS_ERR_NOT_DIR;
        }

        rc = current->ops->lookup(current, comps[i].name, &next);
        if (rc != VFS_OK)
        {
            vfs_inode_dereference(current);
            return rc;
        }

        vfs_inode_dereference(current);
        current = next;
    }

    *out = current;
    return VFS_OK;
}

/* ------------------------------------------------------------------ */
/* Files                                                              */
/* ------------------------------------------------------------------ */

int vfs_open(const char *path, uint32_t flags, vfs_file_t **out)
{
    vfs_inode_t *inode = NULL;
    vfs_file_t *file;
    int rc;

    if (!out || flags == 0 ||
        (flags & ~(VFS_O_RDONLY | VFS_O_WRONLY)) != 0)
        return VFS_ERR_INVALID;

    rc = vfs_lookup(path, &inode);
    if (rc != VFS_OK)
        return rc;

    file = kmalloc(sizeof(*file));
    if (!file)
    {
        vfs_inode_dereference(inode);
        return VFS_ERR_NO_MEMORY;
    }

    file->inode = inode;
    file->pos = 0;
    file->flags = flags;
    if (inode->sb)
        inode->sb->open_files++;

    *out = file;
    return VFS_OK;
}

int vfs_read(vfs_file_t *file, void *buf, size_t len, size_t *done)
{
    int rc;

    if (!file || !file->inode || !buf || !done)
        return VFS_ERR_INVALID;

    *done = 0;
    if (file->inode->type == VFS_DIR)
        return VFS_ERR_IS_DIR;
    if (!(file->flags & VFS_O_RDONLY))
        return VFS_ERR_INVALID;
    if (!file->inode->ops || !file->inode->ops->read)
        return VFS_ERR_INVALID;

    rc = file->inode->ops->read(file->inode, buf, len, file->pos, done);
    if (rc == VFS_OK)
        file->pos += (uint32_t)*done;
    return rc;
}

int vfs_write(vfs_file_t *file, const void *buf, size_t len, size_t *done)
{
    int rc;

    if (!file || !file->inode || !buf || !done)
        return VFS_ERR_INVALID;

    *done = 0;
    if (file->inode->type == VFS_DIR)
        return VFS_ERR_IS_DIR;
    if (!(file->flags & VFS_O_WRONLY))
        return VFS_ERR_INVALID;
    if (!file->inode->ops || !file->inode->ops->write)
        return VFS_ERR_READ_ONLY;

    rc = file->inode->ops->write(file->inode, buf, len, file->pos, done);
    if (rc == VFS_OK)
        file->pos += (uint32_t)*done;
    return rc;
}

int vfs_readdir(vfs_file_t *file, char *name, size_t cap, uint32_t *ino)
{
    int rc;

    if (!file || !file->inode || !name || !ino || cap == 0)
        return VFS_ERR_INVALID;

    if (file->inode->type != VFS_DIR)
        return VFS_ERR_NOT_DIR;
    if (!file->inode->ops || !file->inode->ops->readdir)
        return VFS_ERR_NOT_DIR;

    rc = file->inode->ops->readdir(file->inode, file->pos, name, cap, ino);
    if (rc == VFS_OK)
        file->pos++;
    return rc;
}

int vfs_close(vfs_file_t *file)
{
    if (!file)
        return VFS_ERR_INVALID;

    if (file->inode)
    {
        if (file->inode->sb && file->inode->sb->open_files > 0)
            file->inode->sb->open_files--;
        vfs_inode_dereference(file->inode);
    }
    kfree(file);
    return VFS_OK;
}

int vfs_stat(vfs_inode_t *inode, vfs_stat_t *out)
{
    if (!inode || !out)
        return VFS_ERR_INVALID;

    if (inode->ops && inode->ops->stat)
        return inode->ops->stat(inode, out);

    out->ino = inode->ino;
    out->type = inode->type;
    out->size = inode->size;
    out->mode = inode->mode;
    out->nlink = inode->nlink;
    return VFS_OK;
}
