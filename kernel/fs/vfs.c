// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/vfs.h>

#include <kernel/audit.h>
#include <kernel/errno.h>
#include <kernel/kmalloc.h>
#include <kernel/sched.h>
#include <string.h>

/**
 * VFS core: mount tree, lexical path normalization, mount traversal,
 * provider dispatch and reference counting.
 *
 * No filesystem policy lives here beyond the namespace and the shared
 * access checks: everything below an inode is delegated to the inode
 * operations (inode-ops backend) or to the mount's provider (provider
 * backend).  See kernel/include/kernel/vfs.h for the contracts.
 *
 * The only allocations made here are the mount (at mount) and the
 * open-file handle (at open).  Inode structs are allocated by the
 * filesystems and freed here at the final dereference.
 */

static mount_t *mount_table = NULL;
static mount_t *mount_root = NULL;
static uint32_t mount_next_id = 1;
static spinlock_t mount_lock = SPINLOCK_INIT;

/*
 * Mount reference counting (task 02 V4).
 *
 * refcnt counts every reference to a mount other than the inodes that live
 * on it: the global-root attachment, a parent's child entry, a process
 * namespace root, and a bind mount's backing pointer.  The root inode is
 * owned by the mount itself.  A mount is freed only when refcnt and
 * live_inodes are both zero; the inode destructor and mount_put() race to
 * claim that final release under mount_lock.
 */
static void mount_get(mount_t *m)
{
    if (m)
        __atomic_add_fetch(&m->refcnt, 1, __ATOMIC_RELAXED);
}

static void mount_put(mount_t *m);

static void mount_destroy(mount_t *m)
{
    mount_t *backing = m->backing;

    m->backing = NULL;
    if (backing)
        mount_put(backing);
    if (m->ops && m->ops->destroy_super)
        m->ops->destroy_super(m);
    kfree(m);
}

static void mount_try_destroy(mount_t *m)
{
    if (!m || m->dying)
        return;
    if (__atomic_load_n(&m->refcnt, __ATOMIC_ACQUIRE) != 0)
        return;
    if (__atomic_load_n(&m->live_inodes, __ATOMIC_ACQUIRE) != 0)
        return;

    spin_lock(&mount_lock);
    if (m->dying ||
        __atomic_load_n(&m->refcnt, __ATOMIC_RELAXED) != 0 ||
        __atomic_load_n(&m->live_inodes, __ATOMIC_RELAXED) != 0)
    {
        spin_unlock(&mount_lock);
        return;
    }
    m->dying = 1;
    for (mount_t **link = &mount_table; *link; link = &(*link)->next)
    {
        if (*link == m)
        {
            *link = m->next;
            break;
        }
    }
    spin_unlock(&mount_lock);

    mount_destroy(m);
}

static void mount_put(mount_t *m)
{
    uint32_t old;

    if (!m)
        return;
    old = __atomic_load_n(&m->refcnt, __ATOMIC_ACQUIRE);
    do
    {
        if (old == 0)
            return;
    } while (!__atomic_compare_exchange_n(&m->refcnt, &old, old - 1, 0,
                                          __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    if (old != 1)
        return;

    /*
     * Last namespace reference: release the mount's root inode.  If it was
     * the last inode, its destructor sees refcnt 0 and performs the final
     * release; otherwise the mount stays until the last inode goes.
     */
    {
        vfs_inode_t *root = m->root;

        m->root = NULL;
        if (root)
        {
            vfs_inode_dereference(root);
            return;
        }
    }
    mount_try_destroy(m);
}

/* Is @m in the tree rooted at @root?  Caller holds mount_lock. */
static int mount_is_under_locked(const mount_t *m, const mount_t *root)
{
    for (; m; m = m->parent)
    {
        if (m == root)
            return 1;
    }
    return 0;
}

/*
 * Path of @m relative to the tree rooted at @root, or NULL when @m is not
 * under @root.  Mount paths are stored relative to their own tree root, so
 * the ancestor's prefix is simply stripped.  @buf is used when the result
 * is @m itself (its stored path is not "/" unless it is the tree root).
 */
static const char *mount_rel_path(const mount_t *m, const mount_t *root,
                                  char *buf, size_t cap)
{
    const char *p;
    const char *r;
    size_t rl;

    if (m == root)
    {
        if (cap < 2)
            return NULL;
        buf[0] = '/';
        buf[1] = '\0';
        return buf;
    }

    p = m->path;
    r = root->path;
    rl = strlen(r);
    if (rl == 1 && r[0] == '/')
        return p;
    if (memcmp(p, r, rl) != 0 || p[rl] != '/')
        return NULL;
    return p + rl;
}

/*
 * Find the mount at @path in the tree rooted at @root.  Two trees may name
 * different mounts "/mnt", so an exact string match only counts when the
 * mount is a descendant of @root.
 */
static mount_t *mount_find_exact_locked(mount_t *root, const char *path)
{
    char relbuf[VFS_PATH_MAX];

    if (!root)
        root = mount_root;
    if (!root)
        return NULL;

    for (mount_t *m = mount_table; m; m = m->next)
    {
        const char *rel;

        if (m->dying || !mount_is_under_locked(m, root))
            continue;
        rel = mount_rel_path(m, root, relbuf, sizeof(relbuf));
        if (rel && strcmp(rel, path) == 0)
            return m;
    }
    return NULL;
}

/* Look up mount at @path and return a REFERENCED root inode, or NULL. */
static vfs_inode_t *mount_get_root(mount_t *root, const char *path)
{
    mount_t *m;
    vfs_inode_t *inode = NULL;

    if (!path)
        return NULL;

    spin_lock(&mount_lock);
    m = mount_find_exact_locked(root, path);
    if (m && m->root)
    {
        inode = m->root;
        vfs_inode_reference(inode);
    }
    spin_unlock(&mount_lock);
    return inode;
}


int vfs_init(void)
{
    spin_lock(&mount_lock);
    mount_table = NULL;
    mount_root = NULL;
    mount_next_id = 1;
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

    char cwd_buf[VFS_PATH_MAX];
    cwd = "/";
    task = sched_get_current();
    if (task && task->proc)
    {
        uint32_t cwd_irq;
        spin_lock_irqsave(&task->proc->cwd_lock, &cwd_irq);
        if (task->proc->cwd[0])
        {
            const size_t n = strlen(task->proc->cwd);
            if (n < sizeof(cwd_buf))
            {
                memcpy(cwd_buf, task->proc->cwd, n + 1);
                cwd = cwd_buf;
            }
            else
            {
                spin_unlock_irqrestore(&task->proc->cwd_lock, cwd_irq);
                return VFS_ERR_NAME;
            }
        }
        spin_unlock_irqrestore(&task->proc->cwd_lock, cwd_irq);
    }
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

/* Parent path of an already-normalized absolute path, in @out. */
static void path_parent(const char *normalized, char *out, size_t cap)
{
    size_t len = strlen(normalized);
    size_t cut = len;

    while (cut > 1 && normalized[cut - 1] != '/')
        cut--;
    if (cut <= 1)
    {
        if (cap >= 2)
        {
            out[0] = '/';
            out[1] = '\0';
        }
        return;
    }
    /* Drop the trailing '/' too: "/a/b" -> "/a". */
    if (cut - 1 < cap)
    {
        memcpy(out, normalized, cut - 1);
        out[cut - 1] = '\0';
    }
}

/* ------------------------------------------------------------------ */
/* Mount tree                                                         */
/* ------------------------------------------------------------------ */

mount_t *vfs_mount_by_id(uint32_t id)
{
    mount_t *found = NULL;

    spin_lock(&mount_lock);
    for (mount_t *m = mount_table; m; m = m->next)
    {
        if (m->id == id)
        {
            found = m;
            break;
        }
    }
    spin_unlock(&mount_lock);
    return found;
}

static void mount_link_child(mount_t *parent, mount_t *child)
{
    child->parent = parent;
    child->sibling = parent->children;
    parent->children = child;
}

static void mount_unlink_child(mount_t *child)
{
    mount_t *parent = child->parent;

    if (!parent)
        return;
    for (mount_t **link = &parent->children; *link; link = &(*link)->sibling)
    {
        if (*link == child)
        {
            *link = child->sibling;
            break;
        }
    }
    child->parent = NULL;
    child->sibling = NULL;
}

int vfs_mount(const char *path, const vfs_fs_type_t *type, void *dev)
{
    return vfs_mount_ex(path, type, dev, NULL);
}

int vfs_mount_ex(const char *path, const vfs_fs_type_t *type, void *dev,
                 const mount_sec_t *sec)
{
    return vfs_mount_full(path, type, dev, sec, NULL);
}

int vfs_mount_full(const char *path, const vfs_fs_type_t *type, void *dev,
                   const mount_sec_t *sec, const char *source)
{
    char normalized[VFS_PATH_MAX];
    char parent_path[VFS_PATH_MAX];
    mount_t *m;
    mount_t *root;
    mount_t *parent_mount = NULL;
    vfs_inode_t *parent_inode = NULL;
    uint32_t parent_depth = 0;
    int rc;

    if (!path || !type || !type->mount)
        return VFS_ERR_INVALID;

    rc = path_normalize(path, normalized, sizeof(normalized), NULL, NULL);
    if (rc != VFS_OK)
        return rc;

    root = vfs_root_get();
    if (strcmp(normalized, "/") != 0)
    {
        if (!root)
            return VFS_ERR_NO_MOUNT;
        path_parent(normalized, parent_path, sizeof(parent_path));
        rc = vfs_lookup_at(root, parent_path, &parent_inode);
        if (rc != VFS_OK)
        {
            vfs_root_put(root);
            return rc;
        }
        if (parent_inode->type != VFS_DIR)
        {
            vfs_inode_dereference(parent_inode);
            vfs_root_put(root);
            return VFS_ERR_NOT_DIR;
        }
        parent_mount = parent_inode->sb;
        mount_get(parent_mount); /* keep it alive while we use it below */
        parent_depth = parent_mount->depth;
        vfs_inode_dereference(parent_inode);

        /* An existing final component must be a directory. */
        {
            vfs_inode_t *target = NULL;

            rc = vfs_lookup_at(root, normalized, &target);
            if (rc == VFS_OK)
            {
                const int is_dir = target->type == VFS_DIR;

                vfs_inode_dereference(target);
                if (!is_dir)
                {
                    mount_put(parent_mount);
                    vfs_root_put(root);
                    return VFS_ERR_NOT_DIR;
                }
            }
            else if (rc != VFS_ERR_NOT_FOUND)
            {
                mount_put(parent_mount);
                vfs_root_put(root);
                return rc;
            }
        }
    }

    spin_lock(&mount_lock);
    if (root && mount_find_exact_locked(root, normalized))
    {
        spin_unlock(&mount_lock);
        vfs_root_put(root);
        mount_put(parent_mount);
        return VFS_ERR_EXISTS;
    }
    if (strcmp(normalized, "/") == 0)
    {
        if (mount_root)
        {
            spin_unlock(&mount_lock);
            vfs_root_put(root);
            mount_put(parent_mount);
            return VFS_ERR_EXISTS;
        }
    }
    else if (!mount_root)
    {
        spin_unlock(&mount_lock);
        vfs_root_put(root);
        mount_put(parent_mount);
        return VFS_ERR_NO_MOUNT;
    }
    else if (parent_depth + 1 > VFS_MOUNT_MAX_DEPTH)
    {
        spin_unlock(&mount_lock);
        vfs_root_put(root);
        mount_put(parent_mount);
        return VFS_ERR_TOO_DEEP;
    }
    spin_unlock(&mount_lock);
    vfs_root_put(root);

    m = kmalloc(sizeof(*m));
    if (!m)
    {
        mount_put(parent_mount);
        return VFS_ERR_NO_MEMORY;
    }
    memset(m, 0, sizeof(*m));
    m->type = type;
    m->dev = dev;
    m->lock = (spinlock_t)SPINLOCK_INIT;
    m->mount_sec = sec ? *sec : (mount_sec_t)MOUNT_SEC_INITIALIZER;
    m->refcnt = 1; /* attachment reference: global root or parent child */
    strcpy(m->path, normalized);
    {
        size_t i = 0;

        if (type->name)
        {
            for (; i + 1 < sizeof(m->fstype) && type->name[i]; i++)
                m->fstype[i] = type->name[i];
        }
        m->fstype[i] = '\0';
    }
    {
        const char *src = source ? source : (type->name ? type->name : "");
        size_t i = 0;

        for (; i + 1 < sizeof(m->source) && src[i]; i++)
            m->source[i] = src[i];
        m->source[i] = '\0';
    }

    spin_lock(&mount_lock);
    m->id = mount_next_id++;
    m->depth = parent_mount ? parent_mount->depth + 1 : 0;
    spin_unlock(&mount_lock);

    rc = type->mount(m, dev);
    if (rc != VFS_OK)
    {
        mount_put(parent_mount);
        kfree(m);
        return rc;
    }
    if (!m->root)
    {
        if (m->ops && m->ops->destroy_super)
            m->ops->destroy_super(m);
        mount_put(parent_mount);
        kfree(m);
        return VFS_ERR_INVALID;
    }
    if (m->pops && !m->pops->security)
    {
        /*
         * A provider without a security snapshot could bypass the VFS
         * access check; refuse the mount rather than trust it.
         */
        vfs_inode_dereference(m->root);
        if (m->ops && m->ops->destroy_super)
            m->ops->destroy_super(m);
        mount_put(parent_mount);
        kfree(m);
        return VFS_ERR_INVALID;
    }

    spin_lock(&mount_lock);
    root = mount_root;
    if (mount_find_exact_locked(root, normalized) ||
        (strcmp(normalized, "/") == 0 && mount_root != NULL))
    {
        spin_unlock(&mount_lock);
        vfs_inode_dereference(m->root);
        if (m->ops && m->ops->destroy_super)
            m->ops->destroy_super(m);
        mount_put(parent_mount);
        kfree(m);
        return VFS_ERR_EXISTS;
    }
    m->next = mount_table;
    mount_table = m;
    if (parent_mount)
        mount_link_child(parent_mount, m);
    else
        mount_root = m;
    spin_unlock(&mount_lock);
    return VFS_OK;
}

int vfs_umount(const char *path)
{
    return vfs_umount2(path, 0);
}

int vfs_umount2(const char *path, uint32_t flags)
{
    char normalized[VFS_PATH_MAX];
    mount_t *m;
    mount_t *parent;
    mount_t *root_user;
    int rc;

    if (!path)
        return VFS_ERR_INVALID;
    if ((flags & ~(uint32_t)(MNT_DETACH | MNT_FORCE)) != 0)
        return VFS_ERR_INVALID;

    rc = path_normalize(path, normalized, sizeof(normalized), NULL, NULL);
    if (rc != VFS_OK)
        return rc;

    root_user = vfs_root_get();
    spin_lock(&mount_lock);
    m = mount_find_exact_locked(root_user, normalized);
    if (!m)
    {
        spin_unlock(&mount_lock);
        vfs_root_put(root_user);
        return VFS_ERR_NO_MOUNT;
    }

    if ((flags & (MNT_DETACH | MNT_FORCE)) == 0)
    {
        if (m->children)
        {
            spin_unlock(&mount_lock);
            vfs_root_put(root_user);
            return VFS_ERR_BUSY;
        }

        spin_lock(&m->lock);
        if (m->open_files > 0 ||
            __atomic_load_n(&m->live_inodes, __ATOMIC_ACQUIRE) > 1 ||
            (m->root && __atomic_load_n(&m->root->refcount,
                                       __ATOMIC_ACQUIRE) > 1) ||
            (m != root_user &&
             __atomic_load_n(&m->refcnt, __ATOMIC_ACQUIRE) > 1))
        {
            spin_unlock(&m->lock);
            spin_unlock(&mount_lock);
            vfs_root_put(root_user);
            return VFS_ERR_BUSY;
        }
        spin_unlock(&m->lock);
    }

    /* Detach from the tree.  A detached mount lives on through process
     * roots, bind backings and open inodes until the last reference. */
    parent = m->parent;
    mount_unlink_child(m);
    m->detached = 1;
    if (mount_root == m)
        mount_root = NULL;
    spin_unlock(&mount_lock);
    vfs_root_put(root_user);

    if (parent)
        mount_put(parent); /* the child mount kept its parent alive */
    mount_put(m);          /* the tree-attachment reference */

    return VFS_OK;
}


/*
 * Wrap @src in an inode of mount @m for a bind mount.  The provider backend
 * creates a fresh wrapper around the same provider node; the inode-ops
 * backend gets a wrapper sharing the filesystem-private data but with its
 * own security descriptor (so per-mount flags stay per mount).
 */
static vfs_inode_t *bind_wrap_inode(mount_t *m, vfs_inode_t *src)
{
    vfs_inode_t *inode;

    if (src->pnode)
        return vfs_provider_inode(m, src->pnode);

    inode = kmalloc(sizeof(*inode));
    if (!inode)
        return NULL;
    memset(inode, 0, sizeof(*inode));
    inode->ino = src->ino;
    inode->type = src->type;
    inode->size = src->size;
    inode->nlink = src->nlink;
    inode->refcount = 1;
    inode->sb = m;
    inode->ops = src->ops;
    inode->data = src->data;
    inode->lock = (spinlock_t)SPINLOCK_INIT;
    object_security_copy(&inode->security, &src->security);
    vfs_super_inode_added(m);
    return inode;
}

int vfs_mount_bind(const char *target, const char *source, uint32_t flags)
{
    char tnorm[VFS_PATH_MAX];
    char snorm[VFS_PATH_MAX];
    char parent_path[VFS_PATH_MAX];
    mount_t *root;
    mount_t *src_mount;
    mount_t *parent_mount = NULL;
    mount_t *m;
    vfs_inode_t *src_inode = NULL;
    vfs_inode_t *parent_inode = NULL;
    int rc;

    if (!target || !source)
        return VFS_ERR_INVALID;
    if ((flags & ~(uint32_t)(MS_BIND | MS_RDONLY | MS_NOEXEC | MS_NOSUID)) !=
        0)
        return VFS_ERR_INVALID;

    rc = path_normalize(target, tnorm, sizeof(tnorm), NULL, NULL);
    if (rc != VFS_OK)
        return rc;
    rc = path_normalize(source, snorm, sizeof(snorm), NULL, NULL);
    if (rc != VFS_OK)
        return rc;
    if (strcmp(tnorm, "/") == 0)
        return VFS_ERR_INVALID;

    root = vfs_root_get();
    if (!root)
        return VFS_ERR_NO_MOUNT;

    rc = vfs_lookup_at(root, snorm, &src_inode);
    if (rc != VFS_OK)
    {
        vfs_root_put(root);
        return rc;
    }
    if (src_inode->type != VFS_DIR)
    {
        vfs_inode_dereference(src_inode);
        vfs_root_put(root);
        return VFS_ERR_NOT_DIR;
    }
    src_mount = src_inode->sb;
    mount_get(src_mount);

    /* The target's parent must exist and the target itself be a directory
     * (or absent). */
    path_parent(tnorm, parent_path, sizeof(parent_path));
    rc = vfs_lookup_at(root, parent_path, &parent_inode);
    if (rc != VFS_OK)
    {
        mount_put(src_mount);
        vfs_inode_dereference(src_inode);
        vfs_root_put(root);
        return rc;
    }
    if (parent_inode->type != VFS_DIR)
    {
        vfs_inode_dereference(parent_inode);
        mount_put(src_mount);
        vfs_inode_dereference(src_inode);
        vfs_root_put(root);
        return VFS_ERR_NOT_DIR;
    }
    parent_mount = parent_inode->sb;
    mount_get(parent_mount);
    vfs_inode_dereference(parent_inode);
    {
        vfs_inode_t *target_inode = NULL;

        rc = vfs_lookup_at(root, tnorm, &target_inode);
        if (rc == VFS_OK)
        {
            const int is_dir = target_inode->type == VFS_DIR;

            vfs_inode_dereference(target_inode);
            if (!is_dir)
                rc = VFS_ERR_NOT_DIR;
        }
        else if (rc == VFS_ERR_NOT_FOUND)
        {
            rc = VFS_OK;
        }
    }
    if (rc == VFS_OK &&
        parent_mount->depth + 1 > VFS_MOUNT_MAX_DEPTH)
        rc = VFS_ERR_TOO_DEEP;
    if (rc == VFS_OK)
    {
        spin_lock(&mount_lock);
        if (mount_find_exact_locked(root, tnorm))
            rc = VFS_ERR_EXISTS;
        spin_unlock(&mount_lock);
    }
    vfs_root_put(root);
    if (rc != VFS_OK)
    {
        mount_put(parent_mount);
        mount_put(src_mount);
        vfs_inode_dereference(src_inode);
        return rc;
    }

    m = kmalloc(sizeof(*m));
    if (!m)
    {
        mount_put(parent_mount);
        mount_put(src_mount);
        vfs_inode_dereference(src_inode);
        return VFS_ERR_NO_MEMORY;
    }
    memset(m, 0, sizeof(*m));
    m->lock = (spinlock_t)SPINLOCK_INIT;
    m->type = src_mount->type;
    m->dev = src_mount->dev;
    m->pops = src_mount->pops;
    m->provider_data = src_mount->provider_data;
    m->ops = NULL; /* the backing mount owns provider/super data */
    m->data = NULL;
    m->is_bind = 1;
    m->backing = src_mount; /* the reference taken above */
    m->mount_sec = src_mount->mount_sec;
    /* Bind mounts inherit every flag and may only add restrictions (V4). */
    m->mount_sec.flags |= flags & (MS_RDONLY | MS_NOEXEC | MS_NOSUID);
    m->refcnt = 1;
    memcpy(m->fstype, src_mount->fstype, sizeof(m->fstype));
    m->fstype[sizeof(m->fstype) - 1] = '\0';
    {
        const size_t plen = strlen(snorm);
        const size_t cap = sizeof(m->source);

        m->source[0] = '\0';
        if (plen + 5 < cap)
        {
            memcpy(m->source, "bind:", 5);
            memcpy(m->source + 5, snorm, plen + 1);
        }
        else
        {
            memcpy(m->source, snorm, cap - 1);
            m->source[cap - 1] = '\0';
        }
    }
    strcpy(m->path, tnorm);

    m->root = bind_wrap_inode(m, src_inode);
    vfs_inode_dereference(src_inode);
    if (!m->root)
    {
        mount_put(m->backing);
        mount_put(parent_mount);
        kfree(m);
        return VFS_ERR_NO_MEMORY;
    }

    spin_lock(&mount_lock);
    m->id = mount_next_id++;
    m->depth = parent_mount ? parent_mount->depth + 1 : 0;
    m->next = mount_table;
    mount_table = m;
    mount_link_child(parent_mount, m);
    spin_unlock(&mount_lock);
    return VFS_OK;
}

/* Rebase the paths and depths of @newroot's subtree after a root switch. */
static void mount_rebase_locked(mount_t *newroot, const char *old_prefix)
{
    const size_t plen = strlen(old_prefix);

    for (mount_t *m = mount_table; m; m = m->next)
    {
        if (!mount_is_under_locked(m, newroot))
            continue;
        if (m == newroot)
            strcpy(m->path, "/");
        else if (plen > 1 && memcmp(m->path, old_prefix, plen) == 0)
        {
            char tmp[VFS_PATH_MAX];
            const char *rest = m->path + plen;

            if (*rest == '\0')
                rest = "/";
            memcpy(tmp, rest, strlen(rest) + 1);
            strcpy(m->path, tmp);
        }
        m->depth = 0;
        for (mount_t *p = m->parent; p; p = p->parent)
            m->depth++;
    }
}

int vfs_root_switch(const char *path)
{
    char normalized[VFS_PATH_MAX];
    char old_prefix[VFS_PATH_MAX];
    mount_t *base;
    mount_t *m;
    mount_t *old_root;
    mount_t *dev_m;
    mount_t *parent;
    mount_t *put_dev_parent = NULL;
    mount_t *put_parent = NULL;
    mount_t *put_old = NULL;
    vfs_inode_t *target = NULL;
    int rc;

    if (!path)
        return VFS_ERR_INVALID;
    rc = path_normalize(path, normalized, sizeof(normalized), NULL, NULL);
    if (rc != VFS_OK)
        return rc;

    base = vfs_root_get();
    if (!base)
        return VFS_ERR_NO_MOUNT;

    spin_lock(&mount_lock);
    m = mount_find_exact_locked(base, normalized);
    old_root = mount_root;
    dev_m = old_root ? mount_find_exact_locked(old_root, "/dev") : NULL;
    spin_unlock(&mount_lock);

    if (!m)
    {
        vfs_root_put(base);
        return VFS_ERR_NOT_FOUND;
    }
    if (m == base)
    {
        vfs_root_put(base);
        return VFS_ERR_INVALID;
    }

    /*
     * The kernel /dev mount is carried into the new root.  Its mount point
     * must already exist there, otherwise the switch fails and nothing
     * changes.
     */
    if (dev_m)
    {
        rc = vfs_lookup_at(m, "/dev", &target);
        if (rc != VFS_OK)
        {
            vfs_root_put(base);
            return rc == VFS_ERR_NOT_FOUND ? VFS_ERR_NOT_FOUND : rc;
        }
        vfs_inode_dereference(target);
    }

    spin_lock(&mount_lock);
    /* Revalidate after the unlocked lookups above. */
    if (!mount_is_under_locked(m, base) || m->detached)
    {
        spin_unlock(&mount_lock);
        vfs_root_put(base);
        return VFS_ERR_NOT_FOUND;
    }
    strcpy(old_prefix, m->path);

    old_root = mount_root;
    dev_m = old_root ? mount_find_exact_locked(old_root, "/dev") : NULL;
    if (dev_m && dev_m != m)
    {
        mount_t *dev_parent = dev_m->parent;

        mount_unlink_child(dev_m);
        dev_m->parent = m;
        dev_m->sibling = m->children;
        m->children = dev_m;
        mount_get(m);
        strcpy(dev_m->path, "/dev");
        put_dev_parent = dev_parent;
    }

    parent = m->parent;
    mount_unlink_child(m);
    put_parent = parent;

    mount_root = m; /* the attachment reference moves from parent to root */
    put_old = (old_root && old_root != m) ? old_root : NULL;
    mount_rebase_locked(m, old_prefix);
    spin_unlock(&mount_lock);

    /* Drop outside the mount lock: any of these may be the last reference. */
    if (put_dev_parent)
        mount_put(put_dev_parent);
    if (put_parent)
        mount_put(put_parent);
    if (put_old)
        mount_put(put_old);

    /* Re-root the caller; other processes keep their old tree reference. */
    {
        sched_task_t *task = sched_get_current();
        process_t *proc = task ? task->proc : NULL;

        if (proc)
        {
            mount_t *old;
            char cwd[VFS_PATH_MAX];
            uint32_t irq;
            vfs_inode_t *check = NULL;

            mount_get(m);
            spin_lock_irqsave(&proc->cwd_lock, &irq);
            old = proc->root;
            proc->root = m;
            strcpy(cwd, proc->cwd[0] ? proc->cwd : "/");
            spin_unlock_irqrestore(&proc->cwd_lock, irq);
            mount_put(old);

            if (vfs_lookup_at(m, cwd, &check) != VFS_OK)
            {
                spin_lock_irqsave(&proc->cwd_lock, &irq);
                if (proc->root == m)
                    strcpy(proc->cwd, "/");
                spin_unlock_irqrestore(&proc->cwd_lock, irq);
            }
            else
            {
                vfs_inode_dereference(check);
            }
        }
    }

    vfs_root_put(base);
    return VFS_OK;
}

int vfs_prepare_mount_point(const char *path, uint32_t mode)
{    vfs_inode_t *inode = NULL;
    int rc;

    if (!path)
        return VFS_ERR_INVALID;

    rc = vfs_lookup(path, &inode);
    if (rc == VFS_OK)
    {
        const int is_dir = inode->type == VFS_DIR;

        vfs_inode_dereference(inode);
        return is_dir ? VFS_OK : VFS_ERR_NOT_DIR;
    }
    if (rc != VFS_ERR_NOT_FOUND)
        return rc;

    rc = vfs_mkdir(path, mode);
    if (rc == VFS_OK)
        return VFS_OK;
    /*
     * A read-only root cannot create the directory, but a mount point may
     * be absent: mounting at the path still works.
     */
    if (rc == VFS_ERR_READ_ONLY)
        return VFS_OK;
    return rc;
}

int vfs_mount_enumerate(uint32_t index, vfs_mount_info_t *out, uint32_t *total)
{
    mount_t *root;
    mount_t *found = NULL;
    uint32_t seen = 0;

    if (!total)
        return VFS_ERR_INVALID;

    root = vfs_root_get();
    if (!root)
        return VFS_ERR_NO_MOUNT;

    spin_lock(&mount_lock);
    for (mount_t *m = mount_table; m; m = m->next)
    {
        if (m->dying || m->detached || !mount_is_under_locked(m, root))
            continue;
        if (seen == index && !found)
            found = m;
        seen++;
    }
    *total = seen;
    if (!out)
    {
        spin_unlock(&mount_lock);
        vfs_root_put(root);
        return VFS_OK;
    }
    if (!found)
    {
        spin_unlock(&mount_lock);
        vfs_root_put(root);
        return VFS_ERR_NOT_FOUND;
    }

    memset(out, 0, sizeof(*out));
    out->id = found->id;
    out->flags = found->mount_sec.flags;
    memcpy(out->fstype, found->fstype, sizeof(out->fstype));
    memcpy(out->source, found->source, sizeof(out->source));
    {
        char relbuf[VFS_PATH_MAX];
        const char *rel = mount_rel_path(found, root, relbuf, sizeof(relbuf));

        if (rel)
        {
            size_t n = strlen(rel);

            if (n >= sizeof(out->target))
                n = sizeof(out->target) - 1;
            memcpy(out->target, rel, n);
            out->target[n] = '\0';
        }
    }
    spin_unlock(&mount_lock);
    vfs_root_put(root);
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

void vfs_super_inode_added(mount_t *m)
{
    if (m)
        __atomic_add_fetch(&m->live_inodes, 1, __ATOMIC_RELAXED);
}

/*
 * The reference count is shared across CPUs (fork duplicates file objects,
 * and every path walk references the mount root), so the decrement is a
 * compare-exchange loop: exactly the CPU that drops the count to zero
 * destroys the inode.  Dereferencing a zero count stays a no-op, as before.
 */
void vfs_inode_dereference(vfs_inode_t *inode)
{
    mount_t *m;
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

    m = inode->sb;
    if (m && m->ops && m->ops->destroy_inode)
        m->ops->destroy_inode(inode);
    object_security_release(&inode->security);
    kfree(inode);

    if (m)
    {
        uint32_t live = __atomic_load_n(&m->live_inodes, __ATOMIC_RELAXED);
        while (live > 0 &&
               !__atomic_compare_exchange_n(&m->live_inodes, &live, live - 1,
                                            0, __ATOMIC_RELEASE,
                                            __ATOMIC_RELAXED))
        {
        }
        /* The last inode may have been what kept a detached mount alive. */
        mount_try_destroy(m);
    }
}

/* ------------------------------------------------------------------ */
/* Provider dispatch                                                  */
/* ------------------------------------------------------------------ */

/*
 * Wrap a provider node in a VFS inode.  The provider node is owned by the
 * provider (it stays valid for the mount's lifetime); the inode wrapper is
 * the VFS's own allocation.
 */
vfs_inode_t *vfs_provider_inode(mount_t *m, prov_node_t *node)
{
    vfs_stat_t st;
    vfs_inode_t *inode;
    int rc;

    if (!m || !node || !m->pops || !m->pops->stat)
        return NULL;

    rc = m->pops->stat(node, &st);
    if (rc != VFS_OK)
        return NULL;

    inode = kmalloc(sizeof(*inode));
    if (!inode)
        return NULL;

    memset(inode, 0, sizeof(*inode));
    inode->ino = st.ino;
    inode->type = st.type;
    inode->size = st.size;
    inode->nlink = st.nlink;
    inode->refcount = 1;
    inode->sb = m;
    inode->pnode = node;
    inode->ops = NULL;
    inode->data = NULL;
    inode->lock = (spinlock_t)SPINLOCK_INIT;
    /* The provider owns the descriptor; the wrapper's copy stays empty. */
    object_security_init(&inode->security, 0, 0, 0);
    vfs_super_inode_added(m);
    return inode;
}

/*
 * Resolve one component in @dir through whichever backend it uses.  On
 * success *out is a REFERENCED inode.
 */
static int inode_lookup_child(vfs_inode_t *dir, const char *name,
                              vfs_inode_t **out)
{
    int rc;

    if (!dir || !name || !out)
        return VFS_ERR_INVALID;

    if (dir->pnode)
    {
        prov_node_t *child = NULL;

        if (!dir->sb || !dir->sb->pops || !dir->sb->pops->lookup)
            return VFS_ERR_NOT_DIR;
        rc = dir->sb->pops->lookup(dir->pnode, name, strlen(name), &child);
        if (rc != VFS_OK)
            return rc;
        if (!child)
            return VFS_ERR_INVALID;
        *out = vfs_provider_inode(dir->sb, child);
        return *out ? VFS_OK : VFS_ERR_NO_MEMORY;
    }

    if (!dir->ops || !dir->ops->lookup)
        return VFS_ERR_NOT_DIR;
    return dir->ops->lookup(dir, name, out);
}

/*
 * Consistent security snapshot of @inode.  A provider fills @out itself
 * (acl is a NEW reference); the inode-ops backend copies its descriptor
 * under the inode lock.  Every caller releases @out with
 * object_security_release(), and no lock of the VFS is held while a
 * provider runs.
 */
static int inode_security_snapshot(vfs_inode_t *inode, object_security_t *out)
{
    if (!inode || !out)
        return VFS_ERR_INVALID;

    memset(out, 0, sizeof(*out));

    if (inode->pnode)
    {
        if (!inode->sb || !inode->sb->pops || !inode->sb->pops->security)
            return VFS_ERR_INVALID;
        return inode->sb->pops->security(inode->pnode, out);
    }

    spin_lock(&inode->lock);
    object_security_copy(out, &inode->security);
    spin_unlock(&inode->lock);
    return VFS_OK;
}

/* Mount flags of the filesystem holding @inode. */
static uint32_t inode_mount_flags(const vfs_inode_t *inode)
{
    return inode->sb ? inode->sb->mount_sec.flags : 0u;
}

uint32_t vfs_mount_flags(const vfs_inode_t *inode)
{
    return inode ? inode_mount_flags(inode) : 0u;
}

/* ------------------------------------------------------------------ */
/* Permissions                                                        */
/* ------------------------------------------------------------------ */

/*
 * Discretionary access control through the one shared check
 * (security_check, Auth-A A5).  The current process credential supplies
 * the identity, capabilities and supplementary groups; the inode supplies
 * the object security descriptor and the mount supplies the MS_* flags.
 * There is no uid-0 bypass.
 */
int vfs_permission(vfs_inode_t *inode, uint32_t mask)
{
    cred_t *cred = NULL;
    object_security_t sec;
    unsigned want = 0;
    uint32_t mnt_flags;
    int rc;

    if (!inode)
        return VFS_ERR_INVALID;
    if ((mask & ~(VFS_MAY_READ | VFS_MAY_WRITE | VFS_MAY_EXEC)) != 0)
        return VFS_ERR_INVALID;

    if (mask & VFS_MAY_READ)
        want |= R_READ;
    if (mask & VFS_MAY_WRITE)
        want |= R_WRITE;
    if (mask & VFS_MAY_EXEC)
        want |= R_EXEC;

    cred = cred_current_get();
    if (!cred)
        return VFS_ERR_ACCESS;

    rc = inode_security_snapshot(inode, &sec);
    if (rc != VFS_OK)
    {
        cred_put(cred);
        return rc;
    }

    mnt_flags = inode_mount_flags(inode);
    rc = security_check(cred, &sec, want, mnt_flags,
                        inode->type == VFS_DIR);

    if (rc != 0 && rc != -EROFS)
        klog_audit(LOG_EVENT_AUTH_DENIED, rc, "vfs",
                   "permission denied euid=%u egid=%u mask=0x%x mode=0x%x",
                   (unsigned)cred->euid, (unsigned)cred->egid, want,
                   (unsigned)sec.mode);
    cred_put(cred);
    object_security_release(&sec);

    if (rc == 0)
        return VFS_OK;
    if (rc == -EROFS)
        return VFS_ERR_READ_ONLY;
    return VFS_ERR_ACCESS;
}

/* Reference the current credential, or NULL when there is no process. */
static cred_t *vfs_cred_get(void)
{
    return cred_current_get();
}

/* Sticky-bit rule for unlink/rmdir/rename: entry owner or CAP_FOWNER. */
static int sticky_check(vfs_inode_t *dir, const char *name,
                        const cred_t *cred)
{
    object_security_t dsec;
    object_security_t csec;
    vfs_inode_t *child = NULL;
    int rc;
    int ok;

    rc = inode_security_snapshot(dir, &dsec);
    if (rc != VFS_OK)
        return rc;
    ok = (dsec.mode & MUPIX_MODE_STICKY) != 0;
    object_security_release(&dsec);
    if (!ok)
        return VFS_OK;
    if (cred_has_cap(cred, CAP_FOWNER))
        return VFS_OK;

    rc = inode_lookup_child(dir, name, &child);
    if (rc == VFS_ERR_NOT_FOUND)
        return VFS_OK; /* the mutation reports the missing name */
    if (rc != VFS_OK)
        return rc;

    rc = inode_security_snapshot(child, &csec);
    vfs_inode_dereference(child);
    if (rc != VFS_OK)
        return rc;

    ok = csec.owner_uid == cred->euid;
    object_security_release(&csec);
    return ok ? VFS_OK : VFS_ERR_PERM;
}

/* ------------------------------------------------------------------ */
/* Metadata (chmod / chown / ACL)                                      */
/* ------------------------------------------------------------------ */

/*
 * K12: a write or a truncate drops S_ISUID, and S_ISGID when the group
 * execute bit is set.  Caller holds inode->lock.  Regular files only.
 */
static void inode_clear_setid_locked(vfs_inode_t *inode)
{
    uint16_t mode;

    if (inode->type != VFS_FILE)
        return;

    mode = inode->security.mode;
    mode = (uint16_t)(mode & ~MUPIX_MODE_SETUID);
    if (mode & 0010u)
        mode = (uint16_t)(mode & ~MUPIX_MODE_SETGID);
    inode->security.mode = mode;
}

/* chmod: R_SETATTR, then apply the mode (and sync a present ACL). */
int vfs_chmod(vfs_inode_t *inode, uint16_t mode)
{
    object_security_t sec;
    acl_t *old;
    cred_t *cred;
    attr_change_t ch;
    int rc;

    if (!inode)
        return -EINVAL;

    cred = vfs_cred_get();
    if (!cred)
        return -EACCES;

    rc = inode_security_snapshot(inode, &sec);
    if (rc != VFS_OK)
    {
        cred_put(cred);
        return rc;
    }
    rc = security_check(cred, &sec, R_SETATTR, inode_mount_flags(inode),
                        inode->type == VFS_DIR);
    object_security_release(&sec);
    if (rc < 0)
    {
        cred_put(cred);
        return rc;
    }

    if (inode->pnode)
    {
        ch = (attr_change_t){ .mask = VFS_ATTR_MODE, .mode = mode };
        rc = inode->sb->pops->setattr
                 ? inode->sb->pops->setattr(inode->pnode, &ch, cred)
                 : VFS_ERR_READ_ONLY;
    }
    else
    {
        spin_lock(&inode->lock);
        old = object_security_set_mode(&inode->security, mode);
        spin_unlock(&inode->lock);
        acl_put(old);
        rc = VFS_OK;
    }
    cred_put(cred);
    return rc;
}

/* chown: the chown rules, then the owner/group update and K12. */
int vfs_chown(vfs_inode_t *inode, uid_t uid, gid_t gid)
{
    object_security_t sec;
    cred_t *cred;
    attr_change_t ch;
    int rc;

    if (!inode)
        return -EINVAL;

    cred = vfs_cred_get();
    if (!cred)
        return -EACCES;

    rc = inode_security_snapshot(inode, &sec);
    if (rc != VFS_OK)
    {
        cred_put(cred);
        return rc;
    }
    rc = security_check_chown(cred, &sec, uid, gid, inode_mount_flags(inode));
    object_security_release(&sec);
    if (rc < 0)
    {
        cred_put(cred);
        return rc;
    }

    if (inode->pnode)
    {
        ch = (attr_change_t){ .mask = 0 };
        if (uid != (uid_t)-1)
        {
            ch.mask |= VFS_ATTR_UID;
            ch.uid = uid;
        }
        if (gid != (gid_t)-1)
        {
            ch.mask |= VFS_ATTR_GID;
            ch.gid = gid;
        }
        rc = inode->sb->pops->setattr
                 ? inode->sb->pops->setattr(inode->pnode, &ch, cred)
                 : VFS_ERR_READ_ONLY;
    }
    else
    {
        spin_lock(&inode->lock);
        if (uid != (uid_t)-1)
            inode->security.owner_uid = uid;
        if (gid != (gid_t)-1)
            inode->security.owner_gid = gid;
        /* K12: chown/chgrp always clears both set-id bits on a regular file. */
        if (inode->type == VFS_FILE)
            inode->security.mode =
                (uint16_t)(inode->security.mode &
                           ~(MUPIX_MODE_SETUID | MUPIX_MODE_SETGID));
        spin_unlock(&inode->lock);
        rc = VFS_OK;
    }
    cred_put(cred);
    return rc;
}

/* Read the ACL, deriving the three-entry form from the mode. */
int vfs_acl_get(vfs_inode_t *inode, acl_t **out)
{
    object_security_t sec;
    int rc;

    if (!inode || !out)
        return -EINVAL;
    *out = NULL;

    if (inode->pnode)
    {
        if (!inode->sb->pops->acl_get)
            return -ENOTSUP;
        return inode->sb->pops->acl_get(inode->pnode, out);
    }

    rc = inode_security_snapshot(inode, &sec);
    if (rc != VFS_OK)
        return rc;
    if (sec.acl)
    {
        *out = acl_get(sec.acl);
        rc = *out ? 0 : -ENOMEM;
    }
    else
    {
        rc = acl_from_mode(sec.mode, out);
    }
    object_security_release(&sec);
    return rc;
}

/* COW-replace the ACL after R_SETATTR and resync the mode. */
int vfs_acl_set(vfs_inode_t *inode, const acl_t *acl)
{
    object_security_t sec;
    acl_t *old;
    cred_t *cred;
    int rc;

    if (!inode || !acl)
        return -EINVAL;
    rc = acl_validate(acl);
    if (rc < 0)
        return rc;

    cred = vfs_cred_get();
    if (!cred)
        return -EACCES;

    rc = inode_security_snapshot(inode, &sec);
    if (rc != VFS_OK)
    {
        cred_put(cred);
        return rc;
    }
    rc = security_check(cred, &sec, R_SETATTR, inode_mount_flags(inode),
                        inode->type == VFS_DIR);
    object_security_release(&sec);
    if (rc < 0)
    {
        cred_put(cred);
        return rc;
    }

    if (inode->pnode)
    {
        rc = inode->sb->pops->acl_set
                 ? inode->sb->pops->acl_set(inode->pnode, acl, cred)
                 : VFS_ERR_READ_ONLY;
    }
    else
    {
        acl_t *copy = acl_clone(acl);

        if (!copy)
            rc = -ENOMEM;
        else
        {
            spin_lock(&inode->lock);
            old = inode->security.acl;
            inode->security.acl = copy;
            inode->security.mode = acl_mode_sync(copy, inode->security.mode);
            spin_unlock(&inode->lock);
            acl_put(old);
            rc = VFS_OK;
        }
    }
    cred_put(cred);
    return rc;
}

/* Drop the ACL after R_SETATTR; the mode is left as is. */
int vfs_acl_delete(vfs_inode_t *inode)
{
    object_security_t sec;
    acl_t *old;
    cred_t *cred;
    int rc;

    if (!inode)
        return -EINVAL;

    cred = vfs_cred_get();
    if (!cred)
        return -EACCES;

    rc = inode_security_snapshot(inode, &sec);
    if (rc != VFS_OK)
    {
        cred_put(cred);
        return rc;
    }
    rc = security_check(cred, &sec, R_SETATTR, inode_mount_flags(inode),
                        inode->type == VFS_DIR);
    object_security_release(&sec);
    if (rc < 0)
    {
        cred_put(cred);
        return rc;
    }

    if (inode->pnode)
    {
        rc = inode->sb->pops->acl_delete
                 ? inode->sb->pops->acl_delete(inode->pnode, cred)
                 : VFS_ERR_READ_ONLY;
    }
    else
    {
        spin_lock(&inode->lock);
        old = inode->security.acl;
        inode->security.acl = NULL;
        spin_unlock(&inode->lock);
        acl_put(old);
        rc = VFS_OK;
    }
    cred_put(cred);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Lookup                                                             */
/* ------------------------------------------------------------------ */

mount_t *vfs_root_get(void)
{
    sched_task_t *task = sched_get_current();
    process_t *proc = task ? task->proc : NULL;
    mount_t *root = NULL;

    if (proc)
    {
        uint32_t irq;

        spin_lock_irqsave(&proc->cwd_lock, &irq);
        root = proc->root;
        if (root)
            mount_get(root);
        spin_unlock_irqrestore(&proc->cwd_lock, irq);
    }

    if (!root)
    {
        spin_lock(&mount_lock);
        root = mount_root;
        mount_get(root);
        spin_unlock(&mount_lock);
    }
    return root;
}

void vfs_root_put(mount_t *m)
{
    mount_put(m);
}

int vfs_lookup(const char *path, vfs_inode_t **out)
{
    return vfs_lookup_at(NULL, path, out);
}

int vfs_lookup_at(mount_t *root, const char *path, vfs_inode_t **out)
{
    char normalized[VFS_PATH_MAX];
    mount_t *base = root;
    mount_t *own = NULL;
    vfs_inode_t *current;
    uint32_t count = 0;
    int rc;

    if (!path || !out)
        return VFS_ERR_INVALID;

    rc = path_normalize(path, normalized, sizeof(normalized), NULL, &count);
    if (rc != VFS_OK)
        return rc;

    if (!base)
    {
        own = vfs_root_get();
        base = own;
    }
    current = mount_get_root(base, "/");
    if (own)
        vfs_root_put(own);
    if (!current)
        return VFS_ERR_NO_MOUNT;

    {
        const char *comp = normalized;
        char saved;
        size_t end = 0;

        for (uint32_t i = 0; i < count; i++)
        {
            vfs_inode_t *mounted_root;
            vfs_inode_t *next = NULL;

            /* Start of this component (after the leading '/'). */
            while (*comp == '/')
                comp++;
            end = (size_t)(comp - normalized);
            while (normalized[end] && normalized[end] != '/')
                end++;

            saved = normalized[end];
            normalized[end] = '\0';

            /*
             * Every component is reached by searching its containing
             * directory, so that directory needs execute permission.  The
             * final component is not searched here: its own operation
             * (open, create, ...) applies the permission it needs.
             */
            if (current->type != VFS_DIR)
            {
                normalized[end] = saved;
                vfs_inode_dereference(current);
                return VFS_ERR_NOT_DIR;
            }
            rc = vfs_permission(current, VFS_MAY_EXEC);
            if (rc != VFS_OK)
            {
                normalized[end] = saved;
                vfs_inode_dereference(current);
                return rc;
            }

            /*
             * A mounted filesystem at this accumulated path takes over
             * before the parent filesystem is asked for the component: a
             * mount point need not exist as an entry.
             */
            mounted_root = mount_get_root(base, normalized);
            if (mounted_root)
            {
                normalized[end] = saved;
                vfs_inode_dereference(current);
                current = mounted_root;
                comp = normalized + end;
                continue;
            }

            rc = inode_lookup_child(current, comp, &next);
            normalized[end] = saved;
            vfs_inode_dereference(current);
            if (rc != VFS_OK)
                return rc;
            current = next;
            comp = normalized + end;
        }
    }

    *out = current;
    return VFS_OK;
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
/* Files                                                              */
/* ------------------------------------------------------------------ */

int vfs_open(const char *path, uint32_t flags, vfs_file_t **out)
{
    vfs_inode_t *inode = NULL;
    vfs_file_t *file;
    prov_file_t *pfile = NULL;
    cred_t *cred = NULL;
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
        /*
         * O_TRUNC is a regular-file operation.  A device node has no data
         * to truncate, so the flag is accepted and ignored there (POSIX
         * leaves the effect on special files unspecified; ignoring keeps
         * "echo > /dev/node" working).
         */
        if (inode->type == VFS_FILE)
        {
            rc = vfs_truncate(inode);
            if (rc != VFS_OK)
            {
                vfs_inode_dereference(inode);
                return rc;
            }
        }
    }

    /*
     * A writable open on an inode without a write operation is rejected
     * here, before any filesystem adapter sees it.  This keeps "open for
     * write" honest on the initrd and makes write commands fail cleanly on
     * read-only filesystems.
     */
    if (access & VFS_O_WRONLY)
    {
        if (inode->type == VFS_DIR)
        {
            vfs_inode_dereference(inode);
            return VFS_ERR_IS_DIR;
        }
        if (inode->pnode)
        {
            if (!inode->sb->pops->write)
            {
                vfs_inode_dereference(inode);
                return VFS_ERR_READ_ONLY;
            }
        }
        else if (!inode->ops || !inode->ops->write)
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

    if (inode->pnode)
    {
        cred = vfs_cred_get();
        if (!cred)
        {
            kfree(file);
            vfs_inode_dereference(inode);
            return VFS_ERR_ACCESS;
        }
        rc = inode->sb->pops->open
                 ? inode->sb->pops->open(inode->pnode, flags, cred, &pfile)
                 : VFS_ERR_READ_ONLY;
        cred_put(cred);
        if (rc != VFS_OK || !pfile)
        {
            kfree(file);
            vfs_inode_dereference(inode);
            return rc != VFS_OK ? rc : VFS_ERR_INVALID;
        }
    }

    file->inode = inode;
    file->pfile = pfile;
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
    prov_node_t *pnode = NULL;
    cred_t *cred = NULL;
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

    if (parent->pnode)
    {
        if (!parent->sb->pops->create)
            rc = VFS_ERR_READ_ONLY;
        else
        {
            cred = vfs_cred_get();
            if (!cred)
                rc = VFS_ERR_ACCESS;
            else
            {
                rc = parent->sb->pops->create(parent->pnode, name,
                                              strlen(name), mode, cred,
                                              &pnode);
                cred_put(cred);
            }
        }
        if (rc == VFS_OK)
        {
            inode = vfs_provider_inode(parent->sb, pnode);
            if (!inode)
                rc = VFS_ERR_NO_MEMORY;
        }
    }
    else if (!parent->ops || !parent->ops->create)
    {
        rc = VFS_ERR_READ_ONLY;
    }
    else
    {
        rc = parent->ops->create(parent, name, mode, &inode);
    }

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
    prov_node_t *pnode = NULL;
    cred_t *cred = NULL;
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

    if (parent->pnode)
    {
        if (!parent->sb->pops->mkdir)
            rc = VFS_ERR_READ_ONLY;
        else
        {
            cred = vfs_cred_get();
            if (!cred)
                rc = VFS_ERR_ACCESS;
            else
            {
                rc = parent->sb->pops->mkdir(parent->pnode, name,
                                             strlen(name), mode, cred,
                                             &pnode);
                cred_put(cred);
            }
        }
        if (rc == VFS_OK)
        {
            inode = vfs_provider_inode(parent->sb, pnode);
            if (!inode)
                rc = VFS_ERR_NO_MEMORY;
        }
    }
    else if (!parent->ops || !parent->ops->mkdir)
    {
        rc = VFS_ERR_READ_ONLY;
    }
    else
    {
        rc = parent->ops->mkdir(parent, name, mode, &inode);
    }

    vfs_inode_dereference(parent);
    if (inode)
        vfs_inode_dereference(inode);
    return rc;
}

int vfs_unlink(const char *path)
{
    vfs_inode_t *parent = NULL;
    cred_t *cred = NULL;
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

    cred = vfs_cred_get();
    if (!cred)
    {
        vfs_inode_dereference(parent);
        return VFS_ERR_ACCESS;
    }
    rc = sticky_check(parent, name, cred);
    if (rc == VFS_OK)
    {
        if (parent->pnode)
            rc = parent->sb->pops->unlink
                     ? parent->sb->pops->unlink(parent->pnode, name,
                                                strlen(name), cred)
                     : VFS_ERR_READ_ONLY;
        else if (!parent->ops || !parent->ops->unlink)
            rc = VFS_ERR_READ_ONLY;
        else
            rc = parent->ops->unlink(parent, name);
    }
    cred_put(cred);
    vfs_inode_dereference(parent);
    return rc;
}

int vfs_rmdir(const char *path)
{
    vfs_inode_t *parent = NULL;
    cred_t *cred = NULL;
    char name[VFS_NAME_MAX + 1];
    int rc;

    rc = path_resolve_parent(path, &parent, name, sizeof(name));
    if (rc != VFS_OK)
        return rc;

    rc = vfs_permission(parent, VFS_MAY_WRITE | VFS_MAY_EXEC);
    if (rc != VFS_OK)
    {
        vfs_inode_dereference(parent);
        return rc;
    }

    cred = vfs_cred_get();
    if (!cred)
    {
        vfs_inode_dereference(parent);
        return VFS_ERR_ACCESS;
    }
    rc = sticky_check(parent, name, cred);
    if (rc == VFS_OK)
    {
        if (parent->pnode)
            rc = parent->sb->pops->rmdir
                     ? parent->sb->pops->rmdir(parent->pnode, name,
                                               strlen(name), cred)
                     : VFS_ERR_READ_ONLY;
        else
            rc = VFS_ERR_READ_ONLY; /* no rmdir in the inode-ops backend */
    }
    cred_put(cred);
    vfs_inode_dereference(parent);
    return rc;
}

int vfs_rename(const char *old_path, const char *new_path)
{
    vfs_inode_t *old_parent = NULL;
    vfs_inode_t *new_parent = NULL;
    cred_t *cred = NULL;
    char old_name[VFS_NAME_MAX + 1];
    char new_name[VFS_NAME_MAX + 1];
    int rc;

    if (!old_path || !new_path)
        return VFS_ERR_INVALID;

    rc = path_resolve_parent(old_path, &old_parent, old_name,
                             sizeof(old_name));
    if (rc != VFS_OK)
        return rc;
    rc = path_resolve_parent(new_path, &new_parent, new_name,
                             sizeof(new_name));
    if (rc != VFS_OK)
    {
        vfs_inode_dereference(old_parent);
        return rc;
    }

    if (old_parent->sb != new_parent->sb)
    {
        rc = VFS_ERR_EXDEV;
        goto out;
    }

    rc = vfs_permission(old_parent, VFS_MAY_WRITE | VFS_MAY_EXEC);
    if (rc == VFS_OK)
        rc = vfs_permission(new_parent, VFS_MAY_WRITE | VFS_MAY_EXEC);
    if (rc != VFS_OK)
        goto out;

    cred = vfs_cred_get();
    if (!cred)
    {
        rc = VFS_ERR_ACCESS;
        goto out;
    }
    rc = sticky_check(old_parent, old_name, cred);
    if (rc == VFS_OK)
        rc = sticky_check(new_parent, new_name, cred);
    if (rc != VFS_OK)
        goto out;

    if (old_parent->pnode)
        rc = old_parent->sb->pops->rename
                 ? old_parent->sb->pops->rename(old_parent->pnode, old_name,
                                                strlen(old_name),
                                                new_parent->pnode, new_name,
                                                strlen(new_name), cred)
                 : VFS_ERR_READ_ONLY;
    else if (!old_parent->ops || !old_parent->ops->rename)
        rc = VFS_ERR_READ_ONLY;
    else
        rc = old_parent->ops->rename(old_parent, old_name, new_parent,
                                     new_name);

out:
    if (cred)
        cred_put(cred);
    vfs_inode_dereference(old_parent);
    vfs_inode_dereference(new_parent);
    return rc;
}

int vfs_link(const char *target_path, const char *link_path)
{
    vfs_inode_t *target = NULL;
    vfs_inode_t *parent = NULL;
    cred_t *cred = NULL;
    char name[VFS_NAME_MAX + 1];
    int rc;

    if (!target_path || !link_path)
        return VFS_ERR_INVALID;

    rc = vfs_lookup(target_path, &target);
    if (rc != VFS_OK)
        return rc;
    rc = path_resolve_parent(link_path, &parent, name, sizeof(name));
    if (rc != VFS_OK)
    {
        vfs_inode_dereference(target);
        return rc;
    }

    if (target->sb != parent->sb)
    {
        rc = VFS_ERR_EXDEV;
        goto out;
    }

    rc = vfs_permission(parent, VFS_MAY_WRITE | VFS_MAY_EXEC);
    if (rc != VFS_OK)
        goto out;

    cred = vfs_cred_get();
    if (!cred)
    {
        rc = VFS_ERR_ACCESS;
        goto out;
    }

    if (parent->pnode)
        rc = parent->sb->pops->link
                 ? parent->sb->pops->link(parent->pnode, name, strlen(name),
                                          target->pnode, cred)
                 : VFS_ERR_READ_ONLY;
    else if (!parent->ops || !parent->ops->link)
        rc = VFS_ERR_READ_ONLY;
    else
        rc = parent->ops->link(parent, name, target);

out:
    if (cred)
        cred_put(cred);
    vfs_inode_dereference(parent);
    vfs_inode_dereference(target);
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

    if (inode->pnode)
    {
        cred_t *cred = vfs_cred_get();
        attr_change_t ch = { .mask = VFS_ATTR_SIZE, .size = 0 };

        if (!cred)
            return VFS_ERR_ACCESS;
        rc = inode->sb->pops->setattr
                 ? inode->sb->pops->setattr(inode->pnode, &ch, cred)
                 : VFS_ERR_READ_ONLY;
        cred_put(cred);
        return rc;
    }

    if (!inode->ops || !inode->ops->truncate)
        return VFS_ERR_READ_ONLY;

    spin_lock(&inode->lock);
    rc = inode->ops->truncate(inode);
    if (rc == VFS_OK)
        inode_clear_setid_locked(inode);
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
    else if (file->pfile)
    {
        intptr_t got;

        if (!file->inode->sb->pops->read)
            rc = VFS_ERR_INVALID;
        else
        {
            got = file->inode->sb->pops->read(file->pfile, buf, len,
                                             (int64_t)file->pos);
            if (got < 0)
                rc = (int)got;
            else
            {
                file->pos += (uint32_t)got;
                *done = (size_t)got;
                rc = VFS_OK;
            }
        }
    }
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
    else if (file->pfile)
    {
        intptr_t put;

        if (!file->inode->sb->pops->write)
            rc = VFS_ERR_READ_ONLY;
        else
        {
            int64_t off = (int64_t)file->pos;

            /* O_APPEND: ask the provider for the current size. */
            if (file->flags & VFS_O_APPEND)
            {
                vfs_stat_t st;

                if (file->inode->sb->pops->stat &&
                    file->inode->sb->pops->stat(file->inode->pnode, &st) ==
                        VFS_OK)
                    off = (int64_t)st.size;
                else
                    off = (int64_t)file->inode->size;
            }
            put = file->inode->sb->pops->write(file->pfile, buf, len, off);
            if (put < 0)
                rc = (int)put;
            else
            {
                file->pos = (uint32_t)(off + put);
                *done = (size_t)put;
                rc = VFS_OK;
            }
        }
    }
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
        {
            file->pos += (uint32_t)*done;
            /* K12: writing a regular file clears S_ISUID/S_ISGID. */
            inode_clear_setid_locked(file->inode);
        }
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
    else if (file->pfile)
    {
        dirent_t ent;
        uint64_t cookie = file->pos;

        if (!file->inode->sb->pops->readdir)
            rc = VFS_ERR_NOT_DIR;
        else
        {
            memset(&ent, 0, sizeof(ent));
            rc = file->inode->sb->pops->readdir(file->pfile, &ent, &cookie);
            if (rc == VFS_OK)
            {
                const size_t len = strlen(ent.name);

                if (len + 1 > cap)
                    rc = VFS_ERR_NAME;
                else
                {
                    memcpy(name, ent.name, len + 1);
                    *ino = ent.ino;
                    file->pos = (uint32_t)cookie;
                }
            }
        }
    }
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

    if (file->pfile && file->inode && file->inode->sb &&
        file->inode->sb->pops && file->inode->sb->pops->release)
        file->inode->sb->pops->release(file->pfile);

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

    if (inode->pnode)
    {
        if (!inode->sb || !inode->sb->pops || !inode->sb->pops->stat)
            return VFS_ERR_INVALID;
        /* The provider owns its locks; the VFS holds none here. */
        rc = inode->sb->pops->stat(inode->pnode, out);
        if (rc == VFS_OK)
            out->dev = inode->sb->id;
        return rc;
    }

    /* size is mutable; the read is serialized with writes. */
    spin_lock(&inode->lock);
    if (inode->ops && inode->ops->stat)
        rc = inode->ops->stat(inode, out);
    else
    {
        out->ino = inode->ino;
        out->type = inode->type;
        out->size = inode->size;
        out->mode = inode->security.mode;
        out->nlink = inode->nlink;
        out->uid = inode->security.owner_uid;
        out->gid = inode->security.owner_gid;
        out->rdev = 0;
        rc = VFS_OK;
    }
    if (rc == VFS_OK)
        out->dev = inode->sb ? inode->sb->id : 0;
    spin_unlock(&inode->lock);
    return rc;
}
