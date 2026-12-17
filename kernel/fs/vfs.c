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
static spinlock_t mount_lock = SPINLOCK_INIT;

int vfs_init(void)
{
    spin_lock(&mount_lock);
    mount_list = NULL;
    spin_unlock(&mount_lock);
    return VFS_OK;
}

/* ------------------------------------------------------------------ */
/* Paths                                                              */
/* ------------------------------------------------------------------ */

/*
 * Normalize @path in place into @normalized ("/", "/a", "/a/b") and
 * optionally record the starting byte offset of each component inside
 * @normalized (after its leading '/') in @comp_off[0..*out_count - 1].
 *
 * Avoids the old 8 KiB vfs_component_t[32] stack frame completely.
 */
static int path_normalize(const char *path, char *normalized,
                          size_t normalized_cap, uint16_t *comp_off,
                          uint32_t *out_count)
{
    char tmp[VFS_PATH_MAX];
    uint16_t offs[VFS_MAX_DEPTH];
    uint32_t count = 0;
    size_t pos = 0;
    size_t out = 0;
    size_t len;

    if (!path || !normalized || normalized_cap == 0)
        return VFS_ERR_INVALID;

    len = strlen(path);
    if (len >= VFS_PATH_MAX)
        return VFS_ERR_NAME;

    while (path[pos] != '\0')
    {
        size_t start;
        size_t n = 0;

        while (path[pos] == '/')
            pos++;
        if (path[pos] == '\0')
            break;

        start = pos;
        while (path[pos] != '\0' && path[pos] != '/')
        {
            if (n >= VFS_NAME_MAX)
                return VFS_ERR_NAME;
            pos++;
            n++;
        }

        if (n == 1 && path[start] == '.')
            continue;
        if (n == 2 && path[start] == '.' && path[start + 1] == '.')
        {
            if (count > 0)
            {
                count--;
                out = (size_t)offs[count] - 1;
            }
            continue;
        }

        if (count >= VFS_MAX_DEPTH)
            return VFS_ERR_TOO_DEEP;
        if (out + 1 + n + 1 > sizeof(tmp))
            return VFS_ERR_NAME;

        tmp[out++] = '/';
        offs[count] = (uint16_t)out;
        memcpy(tmp + out, path + start, n);
        out += n;
        count++;
    }

    if (count == 0)
    {
        if (normalized_cap < 2)
            return VFS_ERR_NAME;
        normalized[0] = '/';
        normalized[1] = '\0';
    }
    else
    {
        if (out + 1 > normalized_cap)
            return VFS_ERR_NAME;
        memcpy(normalized, tmp, out);
        normalized[out] = '\0';
    }

    if (comp_off && count > 0)
        memcpy(comp_off, offs, count * sizeof(uint16_t));
    if (out_count)
        *out_count = count;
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
    char joined[VFS_PATH_MAX];
    sched_task_t *task;
    const char *cwd;
    size_t ilen;
    size_t clen;

    if (!in || !out || cap == 0)
        return VFS_ERR_INVALID;

    ilen = strlen(in);
    if (ilen == 0)
        return VFS_ERR_NOT_FOUND; /* empty path: -ENOENT */
    if (ilen >= VFS_PATH_MAX)
        return VFS_ERR_NAME;     /* over-long: -ENAMETOOLONG */

    if (in[0] == '/')
        return path_normalize(in, out, cap, NULL, NULL);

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

    return path_normalize(joined, out, cap, NULL, NULL);
}

/*
 * Resolve @path to its parent directory and final component.  On success
 * *parent_out is a REFERENCED directory inode and name_out holds the leaf.
 */
static int path_resolve_parent(const char *path, vfs_inode_t **parent_out,
                               char *name_out, size_t name_cap)
{
    uint16_t comp_off[VFS_MAX_DEPTH];
    char normalized[VFS_PATH_MAX];
    uint32_t count = 0;
    vfs_inode_t *parent = NULL;
    const char *leaf;
    size_t leaf_len;
    const char *parent_path;
    int rc;

    if (!path || !parent_out || !name_out || name_cap == 0)
        return VFS_ERR_INVALID;

    rc = path_normalize(path, normalized, sizeof(normalized), comp_off, &count);
    if (rc != VFS_OK)
        return rc;
    if (count == 0)
        return VFS_ERR_INVALID; /* "/" has no parent entry */

    leaf = normalized + comp_off[count - 1];
    leaf_len = strlen(leaf);
    if (leaf_len + 1 > name_cap)
        return VFS_ERR_NAME;
    memcpy(name_out, leaf, leaf_len + 1);

    if (count == 1)
    {
        parent_path = "/";
    }
    else
    {
        normalized[comp_off[count - 1] - 1] = '\0';
        parent_path = normalized;
    }

    rc = vfs_lookup(parent_path, &parent);
    if (rc != VFS_OK)
        return rc;
    if (parent->type != VFS_DIR)
    {
        vfs_inode_dereference(parent);
        return VFS_ERR_NOT_DIR;
    }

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

int vfs_inode_try_reference(vfs_inode_t *inode)
{
    uint32_t old;

    if (!inode)
        return 0;

    old = __atomic_load_n(&inode->refcount, __ATOMIC_RELAXED);
    do
    {
        if (old == 0)
            return 0;
    } while (!__atomic_compare_exchange_n(&inode->refcount, &old, old + 1,
                                         0, __ATOMIC_ACQUIRE,
                                         __ATOMIC_RELAXED));
    return 1;
}

void vfs_super_inode_added(vfs_super_t *sb)
{
    if (sb)
        __atomic_add_fetch(&sb->live_inodes, 1, __ATOMIC_RELAXED);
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

    if (sb)
    {
        uint32_t live = __atomic_load_n(&sb->live_inodes, __ATOMIC_RELAXED);
        while (live > 0 &&
               !__atomic_compare_exchange_n(&sb->live_inodes, &live, live - 1,
                                            0, __ATOMIC_RELEASE,
                                            __ATOMIC_RELAXED))
        {
        }
    }
}

/* ------------------------------------------------------------------ */
/* Mount table                                                        */
/* ------------------------------------------------------------------ */

/* Caller holds mount_lock. */
static vfs_super_t *mount_find_locked(const char *path)
{
    for (vfs_super_t *sb = mount_list; sb; sb = sb->next)
        if (strcmp(sb->mount_path, path) == 0)
            return sb;
    return NULL;
}

/* Look up mount at @path and return a REFERENCED root inode, or NULL. */
static vfs_inode_t *mount_get_root(const char *path)
{
    vfs_super_t *sb;
    vfs_inode_t *root = NULL;

    if (!path)
        return NULL;

    spin_lock(&mount_lock);
    sb = mount_find_locked(path);
    if (sb && sb->root)
    {
        root = sb->root;
        vfs_inode_reference(root);
    }
    spin_unlock(&mount_lock);
    return root;
}

int vfs_mount(const char *path, const vfs_fs_type_t *type,
              block_device_t *dev)
{
    uint16_t comp_off[VFS_MAX_DEPTH];
    char normalized[VFS_PATH_MAX];
    uint32_t count = 0;
    vfs_super_t *sb;
    int rc;

    if (!path || !type || !type->mount)
        return VFS_ERR_INVALID;

    rc = path_normalize(path, normalized, sizeof(normalized), comp_off, &count);
    if (rc != VFS_OK)
        return rc;

    spin_lock(&mount_lock);
    if (mount_find_locked(normalized))
    {
        spin_unlock(&mount_lock);
        return VFS_ERR_EXISTS;
    }
    if (strcmp(normalized, "/") == 0)
    {
        /* "/" is the root mount and must be the first one. */
        if (mount_list)
        {
            spin_unlock(&mount_lock);
            return VFS_ERR_EXISTS;
        }
    }
    else if (!mount_find_locked("/"))
    {
        spin_unlock(&mount_lock);
        return VFS_ERR_NO_MOUNT;
    }
    spin_unlock(&mount_lock);

    if (strcmp(normalized, "/") != 0)
    {
        char parent[VFS_PATH_MAX];
        vfs_inode_t *dir = NULL;

        if (count <= 1)
        {
            parent[0] = '/';
            parent[1] = '\0';
        }
        else
        {
            size_t plen = (size_t)comp_off[count - 1] - 1;
            memcpy(parent, normalized, plen);
            parent[plen] = '\0';
        }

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
    sb->lock = (spinlock_t)SPINLOCK_INIT;
    strcpy(sb->mount_path, normalized);

    rc = type->mount(sb, dev);
    if (rc != VFS_OK)
    {
        kfree(sb);
        return rc;
    }
    if (!sb->root)
    {
        if (sb->ops && sb->ops->destroy_super)
            sb->ops->destroy_super(sb);
        kfree(sb);
        return VFS_ERR_INVALID;
    }

    spin_lock(&mount_lock);
    if (mount_find_locked(normalized) ||
        (strcmp(normalized, "/") == 0 && mount_list != NULL))
    {
        spin_unlock(&mount_lock);
        vfs_inode_dereference(sb->root);
        if (sb->ops && sb->ops->destroy_super)
            sb->ops->destroy_super(sb);
        kfree(sb);
        return VFS_ERR_EXISTS;
    }
    sb->next = mount_list;
    mount_list = sb;
    spin_unlock(&mount_lock);
    return VFS_OK;
}

int vfs_umount(const char *path)
{
    char normalized[VFS_PATH_MAX];
    vfs_super_t *sb;
    vfs_super_t **link;
    vfs_inode_t *root;
    int rc;

    if (!path)
        return VFS_ERR_INVALID;

    rc = path_normalize(path, normalized, sizeof(normalized), NULL, NULL);
    if (rc != VFS_OK)
        return rc;

    spin_lock(&mount_lock);
    for (link = &mount_list; *link; link = &(*link)->next)
        if (strcmp((*link)->mount_path, normalized) == 0)
            break;
    sb = *link;
    if (!sb)
    {
        spin_unlock(&mount_lock);
        return VFS_ERR_NO_MOUNT;
    }

    spin_lock(&sb->lock);
    if (sb->open_files > 0 ||
        __atomic_load_n(&sb->live_inodes, __ATOMIC_ACQUIRE) > 1 ||
        (sb->root && __atomic_load_n(&sb->root->refcount, __ATOMIC_ACQUIRE) > 1))
    {
        spin_unlock(&sb->lock);
        spin_unlock(&mount_lock);
        return VFS_ERR_BUSY;
    }
    spin_unlock(&sb->lock);

    *link = sb->next;
    root = sb->root;
    sb->root = NULL;
    spin_unlock(&mount_lock);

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
    uint16_t comp_off[VFS_MAX_DEPTH];
    char normalized[VFS_PATH_MAX];
    uint32_t count = 0;
    vfs_inode_t *current;
    size_t total_len;
    int rc;

    if (!path || !out)
        return VFS_ERR_INVALID;

    rc = path_normalize(path, normalized, sizeof(normalized), comp_off, &count);
    if (rc != VFS_OK)
        return rc;

    current = mount_get_root("/");
    if (!current)
        return VFS_ERR_NO_MOUNT;

    total_len = strlen(normalized);
    for (uint32_t i = 0; i < count; i++)
    {
        size_t end = (i + 1 < count) ? (size_t)comp_off[i + 1] - 1 : total_len;
        char saved = normalized[end];
        const char *comp = normalized + comp_off[i];
        vfs_inode_t *mounted_root;
        vfs_inode_t *next = NULL;

        normalized[end] = '\0';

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
        mounted_root = mount_get_root(normalized);
        if (mounted_root)
        {
            vfs_inode_dereference(current);
            current = mounted_root;
            normalized[end] = saved;
            continue;
        }

        if (!current->ops || !current->ops->lookup)
        {
            vfs_inode_dereference(current);
            return VFS_ERR_NOT_DIR;
        }

        rc = current->ops->lookup(current, comp, &next);
        normalized[end] = saved;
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
        spin_lock(&inode->sb->lock);
        inode->sb->open_files++;
        spin_unlock(&inode->sb->lock);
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

    spin_lock(&inode->lock);
    rc = inode->ops->truncate(inode);
    spin_unlock(&inode->lock);
    return rc;
}

int vfs_read(vfs_file_t *file, void *buf, size_t len, size_t *done)
{
    int rc;

    if (!file || !file->inode || !buf || !done)
        return VFS_ERR_INVALID;

    *done = 0;

    /*
     * file -> inode for the whole operation: the offset stays consistent
     * for every process sharing this file object, and the filesystem sees
     * one operation at a time on this inode (its read hint is inode data).
     */
    spin_lock(&file->lock);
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
    spin_unlock(&file->lock);
    return rc;
}

int vfs_write(vfs_file_t *file, const void *buf, size_t len, size_t *done)
{
    int rc;

    if (!file || !file->inode || !buf || !done)
        return VFS_ERR_INVALID;

    *done = 0;

    spin_lock(&file->lock);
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
    spin_unlock(&file->lock);
    return rc;
}

int vfs_readdir(vfs_file_t *file, char *name, size_t cap, uint32_t *ino)
{
    int rc;

    if (!file || !file->inode || !name || !ino || cap == 0)
        return VFS_ERR_INVALID;

    spin_lock(&file->lock);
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
    spin_unlock(&file->lock);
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
            spin_lock(&file->inode->sb->lock);
            if (file->inode->sb->open_files > 0)
                file->inode->sb->open_files--;
            spin_unlock(&file->inode->sb->lock);
        }
        vfs_inode_dereference(file->inode);
    }
    kfree(file);
    return VFS_OK;
}

int vfs_stat(vfs_inode_t *inode, vfs_stat_t *out)
{
    int rc;

    if (!inode || !out)
        return VFS_ERR_INVALID;

    /* size is mutable; the read is serialized with writes. */
    spin_lock(&inode->lock);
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
    spin_unlock(&inode->lock);
    return rc;
}
