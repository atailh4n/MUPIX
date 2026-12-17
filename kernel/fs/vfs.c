// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/vfs.h>

#include <kernel/kmalloc.h>
#include <kernel/sched.h>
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

/*
 * Resolve @in against the current task's working directory and normalize
 * the result (see vfs.h).  This is the one conversion from a user-visible
 * relative path to the absolute paths the VFS walk consumes; the fd layer
 * calls it before open/stat/unlink/mkdir.
 */
int vfs_path_from_cwd(const char *in, char *out, size_t cap)
{
    vfs_component_t comps[VFS_MAX_DEPTH];
    char joined[VFS_PATH_MAX];
    sched_task_t *task;
    const char *cwd;
    size_t ilen;
    size_t clen;
    uint32_t count = 0;

    if (!in || !out || cap == 0)
        return VFS_ERR_INVALID;

    ilen = strlen(in);
    if (ilen == 0)
        return VFS_ERR_NOT_FOUND; /* empty path: -ENOENT */
    if (ilen >= VFS_PATH_MAX)
        return VFS_ERR_NAME;     /* over-long: -ENAMETOOLONG */

    if (in[0] == '/')
        return path_normalize(in, comps, &count, out, cap);

    task = sched_get_current();
    cwd = (task && task->proc && task->proc->cwd[0]) ? task->proc->cwd : "/";
    clen = strlen(cwd);
    if (clen >= VFS_PATH_MAX)
        return VFS_ERR_NAME;

    if (strcmp(cwd, "/") == 0)
    {
        /* "/" + "/x" would be "//x"; join without the extra separator. */
        if (1 + ilen >= VFS_PATH_MAX)
            return VFS_ERR_NAME;
        joined[0] = '/';
        memcpy(joined + 1, in, ilen + 1);
    }
    else
    {
        if (clen + 1 + ilen >= VFS_PATH_MAX)
            return VFS_ERR_NAME;
        memcpy(joined, cwd, clen);
        joined[clen] = '/';
        memcpy(joined + clen + 1, in, ilen + 1);
    }

    return path_normalize(joined, comps, &count, out, cap);
}

/*
 * Resolve @path to its parent directory and final component.  On success
 * *parent_out is a REFERENCED directory inode and name_out holds the leaf.
 */
static int path_resolve_parent(const char *path, vfs_inode_t **parent_out,
                               char *name_out, size_t name_cap)
{
    vfs_component_t comps[VFS_MAX_DEPTH];
    char normalized[VFS_PATH_MAX];
    char parent_path[VFS_PATH_MAX];
    uint32_t count = 0;
    vfs_inode_t *parent = NULL;
    int rc;

    if (!path || !parent_out || !name_out || name_cap == 0)
        return VFS_ERR_INVALID;

    rc = path_normalize(path, comps, &count, normalized, sizeof(normalized));
    if (rc != VFS_OK)
        return rc;
    if (count == 0)
        return VFS_ERR_INVALID; /* "/" has no parent entry */

    if (strlen(comps[count - 1].name) + 1 > name_cap)
        return VFS_ERR_NAME;

    rc = path_parent(comps, count, parent_path, sizeof(parent_path));
    if (rc != VFS_OK)
        return rc;

    rc = vfs_lookup(parent_path, &parent);
    if (rc != VFS_OK)
        return rc;
    if (parent->type != VFS_DIR)
    {
        vfs_inode_dereference(parent);
        return VFS_ERR_NOT_DIR;
    }

    strcpy(name_out, comps[count - 1].name);
    *parent_out = parent;
    return VFS_OK;
}

/* ------------------------------------------------------------------ */
/* References                                                         */
/* ------------------------------------------------------------------ */

void vfs_inode_reference(vfs_inode_t *inode)
{
    if (inode)
        __atomic_add_fetch(&inode->refcount, 1, __ATOMIC_RELAXED);
}

/*
 * The reference count is shared across CPUs (fork duplicates file objects,
 * and every path walk references the mount root), so the decrement is a
 * compare-exchange loop: exactly the CPU that drops the count to zero
 * destroys the inode.  Dereferencing a zero count stays a no-op, as before.
 */
void vfs_inode_dereference(vfs_inode_t *inode)
{
    vfs_super_t *sb;
    uint32_t old;

    if (!inode)
        return;

    old = __atomic_load_n(&inode->refcount, __ATOMIC_RELAXED);
    do
    {
        if (old == 0)
            return;
    } while (!__atomic_compare_exchange_n(&inode->refcount, &old, old - 1,
                                         0, __ATOMIC_ACQ_REL,
                                         __ATOMIC_RELAXED));
    if (old != 1)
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
/* Permissions                                                        */
/* ------------------------------------------------------------------ */

/*
 * Classic Unix discretionary access control against the current task's
 * effective credentials.  Root bypasses the check; there is exactly one
 * gid (no supplementary groups).  The mask uses the rwx bit order, so the
 * mode's owner/group/other triple can be compared directly.
 */
int vfs_permission(vfs_inode_t *inode, uint32_t mask)
{
    sched_task_t *task;
    uint32_t uid, gid, bits;

    if (!inode)
        return VFS_ERR_INVALID;
    if ((mask & ~(VFS_MAY_READ | VFS_MAY_WRITE | VFS_MAY_EXEC)) != 0)
        return VFS_ERR_INVALID;

    task = sched_get_current();
    uid = (task && task->proc) ? task->proc->uid : 0;
    gid = (task && task->proc) ? task->proc->gid : 0;

    /* Root bypasses DAC entirely (documented policy, not a bug). */
    if (uid == 0)
        return VFS_OK;

    if (inode->uid == uid)
        bits = (inode->mode >> 6) & 7u;
    else if (inode->gid == gid)
        bits = (inode->mode >> 3) & 7u;
    else
        bits = inode->mode & 7u;

    if ((mask & ~bits) != 0)
        return VFS_ERR_ACCESS;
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
         * Every component is reached by searching its containing
         * directory, so that directory needs execute permission.  The
         * final component is not searched here: its own operation (open,
         * create, ...) applies the permission it needs.
         */
        if (current->type != VFS_DIR)
        {
            vfs_inode_dereference(current);
            return VFS_ERR_NOT_DIR;
        }
        rc = vfs_permission(current, VFS_MAY_EXEC);
        if (rc != VFS_OK)
        {
            vfs_inode_dereference(current);
            return rc;
        }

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
    uint32_t access;
    int rc;

    if (!path || !out)
        return VFS_ERR_INVALID;

    access = flags & VFS_O_ACCESS_MASK;
    if (access == 0 || (flags & ~VFS_O_FLAGS_MASK) != 0)
        return VFS_ERR_INVALID;

    rc = vfs_lookup(path, &inode);
    if (rc == VFS_ERR_NOT_FOUND && (flags & VFS_O_CREAT))
        rc = vfs_create(path, 0666u, &inode);
    if (rc != VFS_OK)
        return rc;

    /*
     * DAC on the final inode: read for a readable open (a directory
     * opened this way is a readdir handle, which needs read), write for
     * a writable one.  This is checked before the read-only test so a
     * permission failure (VFS_ERR_ACCESS) stays distinct from
     * VFS_ERR_READ_ONLY.
     */
    if (access & VFS_O_RDONLY)
    {
        rc = vfs_permission(inode, VFS_MAY_READ);
        if (rc != VFS_OK)
        {
            vfs_inode_dereference(inode);
            return rc;
        }
    }
    if (access & VFS_O_WRONLY)
    {
        rc = vfs_permission(inode, VFS_MAY_WRITE);
        if (rc != VFS_OK)
        {
            vfs_inode_dereference(inode);
            return rc;
        }
    }

    if (flags & VFS_O_TRUNC)
    {
        if (inode->type == VFS_DIR)
        {
            vfs_inode_dereference(inode);
            return VFS_ERR_IS_DIR;
        }
        if (!(access & VFS_O_WRONLY))
        {
            vfs_inode_dereference(inode);
            return VFS_ERR_INVALID; /* truncation needs a writable open */
        }
        rc = vfs_truncate(inode);
        if (rc != VFS_OK)
        {
            vfs_inode_dereference(inode);
            return rc;
        }
    }

    /*
     * A writable open on a read-only inode is rejected here, before any
     * filesystem adapter sees it.  This keeps "open for write" honest on
     * the initrd and makes write commands fail cleanly on read-only
     * filesystems.
     */
    if (access & VFS_O_WRONLY)
    {
        if (inode->type == VFS_DIR)
        {
            vfs_inode_dereference(inode);
            return VFS_ERR_IS_DIR;
        }
        if (!inode->ops || !inode->ops->write)
        {
            vfs_inode_dereference(inode);
            return VFS_ERR_READ_ONLY;
        }
    }

    file = kmalloc(sizeof(*file));
    if (!file)
    {
        vfs_inode_dereference(inode);
        return VFS_ERR_NO_MEMORY;
    }

    file->inode = inode;
    file->pos = 0;
    file->flags = flags;
    file->lock = (spinlock_t)SPINLOCK_INIT;
    if (inode->sb)
    {
        uint32_t irq;
        spin_lock_irqsave(&inode->sb->lock, &irq);
        inode->sb->open_files++;
        spin_unlock_irqrestore(&inode->sb->lock, irq);
    }

    *out = file;
    return VFS_OK;
}

int vfs_create(const char *path, uint32_t mode, vfs_inode_t **out)
{
    vfs_inode_t *parent = NULL;
    vfs_inode_t *inode = NULL;
    char name[VFS_NAME_MAX + 1];
    int rc;

    if (out)
        *out = NULL;

    rc = path_resolve_parent(path, &parent, name, sizeof(name));
    if (rc != VFS_OK)
        return rc;

    /* Creating a name modifies the directory: write and search it. */
    rc = vfs_permission(parent, VFS_MAY_WRITE | VFS_MAY_EXEC);
    if (rc != VFS_OK)
    {
        vfs_inode_dereference(parent);
        return rc;
    }

    if (!parent->ops || !parent->ops->create)
    {
        vfs_inode_dereference(parent);
        return VFS_ERR_READ_ONLY;
    }

    rc = parent->ops->create(parent, name, mode, &inode);
    vfs_inode_dereference(parent);
    if (rc != VFS_OK)
        return rc;
    if (!inode)
        return VFS_ERR_INVALID;

    if (out)
        *out = inode;
    else
        vfs_inode_dereference(inode);
    return VFS_OK;
}

int vfs_mkdir(const char *path, uint32_t mode)
{
    vfs_inode_t *parent = NULL;
    vfs_inode_t *inode = NULL;
    char name[VFS_NAME_MAX + 1];
    int rc;

    rc = path_resolve_parent(path, &parent, name, sizeof(name));
    if (rc != VFS_OK)
        return rc;

    /* Creating a directory modifies the parent: write and search it. */
    rc = vfs_permission(parent, VFS_MAY_WRITE | VFS_MAY_EXEC);
    if (rc != VFS_OK)
    {
        vfs_inode_dereference(parent);
        return rc;
    }

    if (!parent->ops || !parent->ops->mkdir)
    {
        vfs_inode_dereference(parent);
        return VFS_ERR_READ_ONLY;
    }

    rc = parent->ops->mkdir(parent, name, mode, &inode);
    vfs_inode_dereference(parent);
    if (rc != VFS_OK)
        return rc;
    if (inode)
        vfs_inode_dereference(inode);
    return VFS_OK;
}

int vfs_unlink(const char *path)
{
    vfs_inode_t *parent = NULL;
    char name[VFS_NAME_MAX + 1];
    int rc;

    rc = path_resolve_parent(path, &parent, name, sizeof(name));
    if (rc != VFS_OK)
        return rc;

    /* Removing a name modifies the directory: write and search it. */
    rc = vfs_permission(parent, VFS_MAY_WRITE | VFS_MAY_EXEC);
    if (rc != VFS_OK)
    {
        vfs_inode_dereference(parent);
        return rc;
    }

    if (!parent->ops || !parent->ops->unlink)
    {
        vfs_inode_dereference(parent);
        return VFS_ERR_READ_ONLY;
    }

    rc = parent->ops->unlink(parent, name);
    vfs_inode_dereference(parent);
    return rc;
}

int vfs_truncate(vfs_inode_t *inode)
{
    uint32_t irq;
    int rc;

    if (!inode)
        return VFS_ERR_INVALID;
    if (inode->type == VFS_DIR)
        return VFS_ERR_IS_DIR;

    /* Truncating modifies the file contents: write permission. */
    rc = vfs_permission(inode, VFS_MAY_WRITE);
    if (rc != VFS_OK)
        return rc;

    if (!inode->ops || !inode->ops->truncate)
        return VFS_ERR_READ_ONLY;

    spin_lock_irqsave(&inode->lock, &irq);
    rc = inode->ops->truncate(inode);
    spin_unlock_irqrestore(&inode->lock, irq);
    return rc;
}

int vfs_read(vfs_file_t *file, void *buf, size_t len, size_t *done)
{
    uint32_t irq;
    int rc;

    if (!file || !file->inode || !buf || !done)
        return VFS_ERR_INVALID;

    *done = 0;

    /*
     * file -> inode for the whole operation: the offset stays consistent
     * for every process sharing this file object, and the filesystem sees
     * one operation at a time on this inode (its read hint is inode data).
     */
    spin_lock_irqsave(&file->lock, &irq);
    if (file->inode->type == VFS_DIR)
        rc = VFS_ERR_IS_DIR;
    else if (!(file->flags & VFS_O_RDONLY))
        rc = VFS_ERR_INVALID;
    else if (!file->inode->ops || !file->inode->ops->read)
        rc = VFS_ERR_INVALID;
    else
    {
        spin_lock(&file->inode->lock);
        rc = file->inode->ops->read(file->inode, buf, len, file->pos, done);
        if (rc == VFS_OK)
            file->pos += (uint32_t)*done;
        spin_unlock(&file->inode->lock);
    }
    spin_unlock_irqrestore(&file->lock, irq);
    return rc;
}

int vfs_write(vfs_file_t *file, const void *buf, size_t len, size_t *done)
{
    uint32_t irq;
    int rc;

    if (!file || !file->inode || !buf || !done)
        return VFS_ERR_INVALID;

    *done = 0;

    spin_lock_irqsave(&file->lock, &irq);
    if (file->inode->type == VFS_DIR)
        rc = VFS_ERR_IS_DIR;
    else if (!(file->flags & VFS_O_WRONLY))
        rc = VFS_ERR_INVALID;
    else if (!file->inode->ops || !file->inode->ops->write)
        rc = VFS_ERR_READ_ONLY;
    else
    {
        spin_lock(&file->inode->lock);
        /* O_APPEND: every write starts at the current end of the file. */
        if (file->flags & VFS_O_APPEND)
            file->pos = file->inode->size;

        rc = file->inode->ops->write(file->inode, buf, len, file->pos, done);
        if (rc == VFS_OK)
            file->pos += (uint32_t)*done;
        spin_unlock(&file->inode->lock);
    }
    spin_unlock_irqrestore(&file->lock, irq);
    return rc;
}

int vfs_readdir(vfs_file_t *file, char *name, size_t cap, uint32_t *ino)
{
    uint32_t irq;
    int rc;

    if (!file || !file->inode || !name || !ino || cap == 0)
        return VFS_ERR_INVALID;

    spin_lock_irqsave(&file->lock, &irq);
    if (file->inode->type != VFS_DIR)
        rc = VFS_ERR_NOT_DIR;
    else if (!file->inode->ops || !file->inode->ops->readdir)
        rc = VFS_ERR_NOT_DIR;
    else
    {
        /*
         * A directory's private data is immutable (its first cluster), so
         * readdir only needs the file lock guarding the directory offset.
         */
        rc = file->inode->ops->readdir(file->inode, file->pos, name, cap, ino);
        if (rc == VFS_OK)
            file->pos++;
    }
    spin_unlock_irqrestore(&file->lock, irq);
    return rc;
}

int vfs_close(vfs_file_t *file)
{
    if (!file)
        return VFS_ERR_INVALID;

    if (file->inode)
    {
        if (file->inode->sb)
        {
            uint32_t irq;
            spin_lock_irqsave(&file->inode->sb->lock, &irq);
            if (file->inode->sb->open_files > 0)
                file->inode->sb->open_files--;
            spin_unlock_irqrestore(&file->inode->sb->lock, irq);
        }
        vfs_inode_dereference(file->inode);
    }
    kfree(file);
    return VFS_OK;
}

int vfs_stat(vfs_inode_t *inode, vfs_stat_t *out)
{
    uint32_t irq;
    int rc;

    if (!inode || !out)
        return VFS_ERR_INVALID;

    /* size is mutable; the read is serialized with writes. */
    spin_lock_irqsave(&inode->lock, &irq);
    if (inode->ops && inode->ops->stat)
        rc = inode->ops->stat(inode, out);
    else
    {
        out->ino = inode->ino;
        out->type = inode->type;
        out->size = inode->size;
        out->mode = inode->mode;
        out->nlink = inode->nlink;
        rc = VFS_OK;
    }
    spin_unlock_irqrestore(&inode->lock, irq);
    return rc;
}
