// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/fs.h>
#include <kernel/mupixfs_vfs.h>
#include <kernel/vfs.h>
#include <kernel/kmalloc.h>
#include <kernel/errno.h>
#include <string.h>
#include <kernel/console.h>
#include <kernel/types.h>
#include <arch/spinlock.h>

static void *mupixfs_base = NULL;
static struct mupixfs_header *header = NULL;
static struct mupixfs_entry *entries = NULL;

static size_t mupixfs_entry_namelen(const struct mupixfs_entry *e)
{
    size_t n = 0;

    while (n < sizeof(e->name) && e->name[n] != '\0')
        n++;
    return n;
}

static int mupixfs_name_eq(const struct mupixfs_entry *e, const char *name)
{
    size_t elen = mupixfs_entry_namelen(e);
    size_t nlen = strlen(name);

    return elen == nlen && memcmp(e->name, name, nlen) == 0;
}

/* Does @name lie below directory @prefix (exact prefix plus '/')? */
static int mupixfs_under_prefix(const char *name, const char *prefix, size_t plen)
{
    if (plen == 0)
        return 1;
    return memcmp(name, prefix, plen) == 0 && name[plen] == '/';
}

/* Length of the first path component of @name. */
static size_t mupixfs_component_len(const char *name)
{
    size_t n = 0;

    while (name[n] && name[n] != '/')
        n++;
    return n;
}

static int mupixfs_entry_valid(const struct mupixfs_entry *e)
{
    uint64_t data_start;

    if (!header)
        return 0;
    data_start = (uint64_t)sizeof(struct mupixfs_header) +
                 (uint64_t)header->num_files * sizeof(struct mupixfs_entry);
    if ((uint64_t)e->offset < data_start)
        return 0;
    if ((uint64_t)e->offset + (uint64_t)e->size > (uint64_t)header->image_size)
        return 0;
    return 1;
}

void mupixfs_init(void *mmap_addr, size_t mapped_size)
{
    struct mupixfs_header *hdr;
    uint32_t max_entries;

    mupixfs_base = NULL;
    header = NULL;
    entries = NULL;

    if (!mmap_addr || mapped_size < sizeof(*hdr))
        return;

    hdr = (struct mupixfs_header *)mmap_addr;

    // Magic control (null terminator is not included as we're searching for MFF1)
    if (memcmp(hdr->magic, MUPIXFS_MAGIC, 4))
    {
        console_clear();
        console_puts("[ERR]: MUPIXFS magic mismatch."); console_putc('\n');
        console_puts("Found instead: ");
        console_put_hex(*(uint32_t *)hdr->magic);
        console_putc('\n');
        return;
    }

    if (hdr->image_size < sizeof(*hdr) || hdr->image_size > mapped_size)
    {
        console_puts("[ERR]: MUPIXFS invalid image size\n");
        return;
    }

    max_entries = (hdr->image_size - (uint32_t)sizeof(struct mupixfs_header)) /
                  (uint32_t)sizeof(struct mupixfs_entry);
    if (hdr->num_files > max_entries)
    {
        console_puts("[ERR]: MUPIXFS entry table exceeds image size\n");
        return;
    }

    mupixfs_base = (void *)mmap_addr;
    header = hdr;
    // sizeof(struct mupixfs_header) = 12 bytes (4 magic + 4 num_files + 4 image_size)
    entries = (struct mupixfs_entry *)((uint8_t *)mmap_addr + sizeof(struct mupixfs_header));

    console_puts("[OK] initramfs init\n");
}

void *mupixfs_load_file(const char *name, size_t *size)
{
    if (!header || !entries || !name)
        return NULL;

    uint8_t *base = (uint8_t *)mupixfs_base;

    for (uint32_t i = 0; i < header->num_files; i++)
    {
        if (mupixfs_name_eq(&entries[i], name))
        {
            // Security check: ensure the file data lies strictly within the data region
            if (!mupixfs_entry_valid(&entries[i]))
            {
                console_puts("MUPIXFS: File boundary overflow"); console_putc('\n');
                return NULL;
            }
            if (size)
                *size = entries[i].size;
            return (void *)(base + entries[i].offset);
        }
    }

    return NULL;
}

/* ------------------------------------------------------------------ */
/* VFS provider                                                       */
/* ------------------------------------------------------------------ */

/*
 * The initrd is immutable, but metadata (owner, mode, ACL) is not: every
 * provider node carries its own descriptor and lock.  Nodes are cached for
 * the mount's lifetime -- one per initrd entry and one per synthesized
 * directory prefix -- so a chmod is visible to the next lookup and a
 * provider node pointer stays valid until unmount.  vfs_umount refuses
 * while any wrapper inode is alive, so destroy_super can free the cache.
 */

struct prov_node {
    struct mount *mount;      /* owning mount (provider private state) */
    uint32_t ino;
    uint8_t is_dir;
    uint32_t entry;           /* files: index into entries[] */
    char *prefix;             /* directories: path prefix (root: NULL) */
    object_security_t sec;    /* owner, mode and ACL of this node */
    spinlock_t lock;          /* protects sec */
    struct prov_node *next;   /* directory cache chain */
};

struct prov_file {
    struct prov_node *node;
};

typedef struct mupixfs_cache {
    struct prov_node **files; /* num_files + 1; slot 0 is the root */
    struct prov_node *dirs;   /* synthesized directory nodes */
    uint32_t count;
    spinlock_t lock;
} mupixfs_cache_t;

static const char *mupixfs_node_prefix(const struct prov_node *n)
{
    return (n && n->prefix) ? n->prefix : "";
}

/* prefix + "/" + name (or just name at the root) into @out. */
static int mupixfs_join(const char *prefix, const char *name,
                       char *out, size_t cap)
{
    const size_t plen = prefix ? strlen(prefix) : 0;
    const size_t nlen = name ? strlen(name) : 0;
    const size_t need = plen + (plen ? 1 : 0) + nlen + 1;

    if (need > cap)
        return VFS_ERR_NAME;
    if (plen)
    {
        memcpy(out, prefix, plen);
        out[plen] = '/';
        memcpy(out + plen + 1, name, nlen);
        out[plen + 1 + nlen] = '\0';
    }
    else
    {
        memcpy(out, name, nlen);
        out[nlen] = '\0';
    }
    return VFS_OK;
}

/* Stable synthetic inode number for a directory path prefix. */
static uint32_t mupixfs_synth_ino(const char *prefix)
{
    uint32_t hash = 2166136261u;

    for (const char *p = prefix; p && *p; p++)
    {
        hash ^= (uint8_t)*p;
        hash *= 16777619u;
    }
    return header->num_files + 1u + (hash & 0x3FFFFFFFu);
}

static struct prov_node *mupixfs_node_alloc(mount_t *m, uint32_t ino,
                                            int is_dir, uint32_t entry,
                                            const char *prefix)
{
    struct prov_node *n = kmalloc(sizeof(*n));

    if (!n)
        return NULL;
    memset(n, 0, sizeof(*n));
    n->mount = m;
    n->ino = ino;
    n->is_dir = (uint8_t)(is_dir ? 1 : 0);
    n->entry = entry;
    n->lock = (spinlock_t)SPINLOCK_INIT;
    if (prefix)
    {
        const size_t len = strlen(prefix);

        n->prefix = kmalloc(len + 1);
        if (!n->prefix)
        {
            kfree(n);
            return NULL;
        }
        memcpy(n->prefix, prefix, len + 1);
    }
    object_security_init(&n->sec, m->mount_sec.uid, m->mount_sec.gid,
                         is_dir ? m->mount_sec.dir_mode
                                : m->mount_sec.file_mode);
    return n;
}

static void mupixfs_node_free(struct prov_node *n)
{
    if (!n)
        return;
    object_security_release(&n->sec);
    kfree(n->prefix);
    kfree(n);
}

/*
 * Cached node for initrd entry @idx.  Two concurrent lookups may both build
 * a node; the loser is released and the published one wins, exactly like
 * the old inode cache.
 */
static struct prov_node *mupixfs_file_cached(mount_t *m, uint32_t idx)
{
    mupixfs_cache_t *cache = m->provider_data;
    struct prov_node *n;
    uint32_t flags;

    spin_lock_irqsave(&cache->lock, &flags);
    n = cache->files[idx + 1];
    spin_unlock_irqrestore(&cache->lock, flags);
    if (n)
        return n;

    n = mupixfs_node_alloc(m, idx + 1, 0, idx, NULL);
    if (!n)
        return NULL;

    spin_lock_irqsave(&cache->lock, &flags);
    if (cache->files[idx + 1])
    {
        struct prov_node *published = cache->files[idx + 1];

        spin_unlock_irqrestore(&cache->lock, flags);
        mupixfs_node_free(n);
        return published;
    }
    cache->files[idx + 1] = n;
    spin_unlock_irqrestore(&cache->lock, flags);
    return n;
}

/* Cached node for the directory at path @prefix. */
static struct prov_node *mupixfs_dir_cached(mount_t *m, const char *prefix)
{
    mupixfs_cache_t *cache = m->provider_data;
    struct prov_node *n;
    uint32_t flags;

    spin_lock_irqsave(&cache->lock, &flags);
    for (n = cache->dirs; n; n = n->next)
    {
        if (strcmp(mupixfs_node_prefix(n), prefix) == 0)
        {
            spin_unlock_irqrestore(&cache->lock, flags);
            return n;
        }
    }
    spin_unlock_irqrestore(&cache->lock, flags);

    n = mupixfs_node_alloc(m, mupixfs_synth_ino(prefix), 1, 0, prefix);
    if (!n)
        return NULL;

    spin_lock_irqsave(&cache->lock, &flags);
    for (struct prov_node *e = cache->dirs; e; e = e->next)
    {
        if (strcmp(mupixfs_node_prefix(e), prefix) == 0)
        {
            spin_unlock_irqrestore(&cache->lock, flags);
            mupixfs_node_free(n);
            return e;
        }
    }
    n->next = cache->dirs;
    cache->dirs = n;
    spin_unlock_irqrestore(&cache->lock, flags);
    return n;
}

/* ------------------------------------------------------------------ */
/* Provider operations                                                */
/* ------------------------------------------------------------------ */

static int mupixfs_prov_lookup(prov_node_t *pn, const char *name, size_t len,
                               prov_node_t **out)
{
    struct prov_node *dir = pn;
    mupixfs_cache_t *cache;
    char comp[VFS_NAME_MAX + 1];
    char full[MUPIXFS_MAX_FILENAME];
    const char *prefix;
    int rc;

    if (!dir || !name || !out || !dir->is_dir)
        return VFS_ERR_INVALID;
    if (len == 0 || len >= sizeof(comp))
        return VFS_ERR_NAME;
    if (!header || !entries)
        return VFS_ERR_NO_MOUNT;

    memcpy(comp, name, len);
    comp[len] = '\0';

    cache = (mupixfs_cache_t *)dir->mount->provider_data;
    if (!cache)
        return VFS_ERR_NO_MOUNT;

    prefix = mupixfs_node_prefix(dir);
    rc = mupixfs_join(prefix, comp, full, sizeof(full));
    if (rc != VFS_OK)
        return rc;

    /* A real entry at the exact path wins over a directory prefix. */
    for (uint32_t i = 0; i < header->num_files; i++)
    {
        if (!mupixfs_name_eq(&entries[i], full))
            continue;
        struct prov_node *n = mupixfs_file_cached(dir->mount, i);

        if (!n)
            return VFS_ERR_NO_MEMORY;
        *out = n;
        return VFS_OK;
    }

    /* No exact file: is @full a directory prefix of a nested entry? */
    {
        const size_t flen = strlen(full);

        for (uint32_t i = 0; i < header->num_files; i++)
        {
            const size_t elen = mupixfs_entry_namelen(&entries[i]);

            if (elen > flen && entries[i].name[flen] == '/' &&
                memcmp(entries[i].name, full, flen) == 0)
            {
                struct prov_node *n = mupixfs_dir_cached(dir->mount, full);

                if (!n)
                    return VFS_ERR_NO_MEMORY;
                *out = n;
                return VFS_OK;
            }
        }
    }

    return VFS_ERR_NOT_FOUND;
}

static int mupixfs_prov_stat(prov_node_t *pn, vfs_stat_t *st)
{
    struct prov_node *n = pn;

    if (!n || !st)
        return VFS_ERR_INVALID;

    memset(st, 0, sizeof(*st));
    spin_lock(&n->lock);
    st->ino = n->ino;
    st->type = n->is_dir ? VFS_DIR : VFS_FILE;
    st->size = n->is_dir ? 0 : entries[n->entry].size;
    st->mode = n->sec.mode;
    st->nlink = 1;
    st->uid = n->sec.owner_uid;
    st->gid = n->sec.owner_gid;
    spin_unlock(&n->lock);
    return VFS_OK;
}

static int mupixfs_prov_security(prov_node_t *pn, object_security_t *out)
{
    struct prov_node *n = pn;

    if (!n || !out)
        return VFS_ERR_INVALID;

    spin_lock(&n->lock);
    out->owner_uid = n->sec.owner_uid;
    out->owner_gid = n->sec.owner_gid;
    out->mode = n->sec.mode;
    out->acl = acl_get(n->sec.acl);
    spin_unlock(&n->lock);
    return VFS_OK;
}

static int mupixfs_prov_open(prov_node_t *pn, unsigned flags,
                             const cred_t *c, prov_file_t **out)
{
    struct prov_file *f;

    (void)c;
    if (!pn || !out)
        return VFS_ERR_INVALID;
    if ((flags & VFS_O_ACCESS_MASK) != VFS_O_RDONLY)
        return VFS_ERR_READ_ONLY;

    f = kmalloc(sizeof(*f));
    if (!f)
        return VFS_ERR_NO_MEMORY;
    f->node = pn;
    *out = f;
    return VFS_OK;
}

static int mupixfs_prov_release(prov_file_t *pf)
{
    kfree(pf);
    return VFS_OK;
}

static intptr_t mupixfs_prov_read(prov_file_t *pf, void *buf, size_t n,
                                  int64_t off)
{
    struct prov_file *f = pf;
    struct mupixfs_entry *entry;
    size_t want;

    if (!f || !buf)
        return VFS_ERR_INVALID;
    if (f->node->is_dir)
        return VFS_ERR_IS_DIR;
    if (off < 0)
        return VFS_ERR_INVALID;
    if (f->node->entry >= header->num_files)
        return VFS_ERR_INVALID;

    entry = &entries[f->node->entry];
    if (!mupixfs_entry_valid(entry))
        return VFS_ERR_IO;
    if ((uint64_t)off >= entry->size || n == 0)
        return 0;

    want = entry->size - (size_t)off;
    if (want > n)
        want = n;

    memcpy(buf, (uint8_t *)mupixfs_base + entry->offset + (size_t)off, want);
    return (intptr_t)want;
}

/*
 * List one directory level.  The flat entry table is projected onto the
 * directory's prefix: a direct child is either the rest of an exact entry
 * name with no '/' left (a file) or the first component of a longer name
 * (a directory).  A name appears once, at the position of its first entry.
 * @cookie is the entry index and advances past the returned entry.
 */
static int mupixfs_prov_readdir(prov_file_t *pf, dirent_t *out,
                                uint64_t *cookie)
{
    struct prov_file *f = pf;
    const char *prefix;
    size_t plen;
    uint32_t seen = 0;
    uint32_t index;

    if (!f || !out || !cookie)
        return VFS_ERR_INVALID;
    if (!f->node->is_dir)
        return VFS_ERR_NOT_DIR;
    if (!header || !entries)
        return VFS_ERR_NO_MOUNT;

    prefix = mupixfs_node_prefix(f->node);
    plen = strlen(prefix);
    index = (uint32_t)*cookie;

    for (uint32_t i = 0; i < header->num_files; i++)
    {
        const char *n = entries[i].name;
        size_t clen;
        int dup = 0;
        int is_dir = 0;

        if (!mupixfs_under_prefix(n, prefix, plen))
            continue;
        n += plen ? plen + 1 : 0;
        if (!*n)
            continue;

        clen = mupixfs_component_len(n);

        /*
         * A name with children is a directory unless an exact file entry
         * with the same name exists (lookup prefers the file).
         */
        if (n[clen] == '/')
        {
            char child[MUPIXFS_MAX_FILENAME];
            char exact[MUPIXFS_MAX_FILENAME];

            memcpy(child, n, clen);
            child[clen] = '\0';
            is_dir = 1;
            if (mupixfs_join(prefix, child, exact, sizeof(exact)) == VFS_OK)
            {
                for (uint32_t k = 0; k < header->num_files; k++)
                {
                    if (mupixfs_name_eq(&entries[k], exact))
                    {
                        is_dir = 0;
                        break;
                    }
                }
            }
        }

        /* Deduplicate: was the same child name produced by an earlier entry? */
        for (uint32_t j = 0; j < i && !dup; j++)
        {
            const char *m = entries[j].name;
            size_t mlen;

            if (!mupixfs_under_prefix(m, prefix, plen))
                continue;
            m += plen ? plen + 1 : 0;
            mlen = mupixfs_component_len(m);
            if (mlen == clen && memcmp(m, n, clen) == 0)
                dup = 1;
        }
        if (dup)
            continue;

        if (seen == index)
        {
            memcpy(out->name, n, clen);
            out->name[clen] = '\0';
            if (is_dir)
            {
                char path[MUPIXFS_MAX_FILENAME];

                if (mupixfs_join(prefix, out->name, path, sizeof(path)) !=
                    VFS_OK)
                    return VFS_ERR_NAME;
                out->ino = mupixfs_synth_ino(path);
            }
            else
            {
                out->ino = i + 1;
            }
            out->type = is_dir ? VFS_DIR : VFS_FILE;
            *cookie = (uint64_t)index + 1;
            return VFS_OK;
        }
        seen++;
    }

    return VFS_ERR_NOT_FOUND;
}

static int mupixfs_prov_setattr(prov_node_t *pn, const attr_change_t *ch,
                                const cred_t *c)
{
    struct prov_node *n = pn;
    acl_t *old = NULL;

    (void)c;
    if (!n || !ch)
        return VFS_ERR_INVALID;
    if (ch->mask & VFS_ATTR_SIZE)
        return VFS_ERR_READ_ONLY;
    if (ch->mask & ~(VFS_ATTR_MODE | VFS_ATTR_UID | VFS_ATTR_GID))
        return VFS_ERR_INVALID;

    spin_lock(&n->lock);
    if (ch->mask & VFS_ATTR_MODE)
        old = object_security_set_mode(&n->sec, ch->mode);
    if (ch->mask & VFS_ATTR_UID)
        n->sec.owner_uid = ch->uid;
    if (ch->mask & VFS_ATTR_GID)
        n->sec.owner_gid = ch->gid;
    /* K12: chown always clears both set-id bits on a regular file. */
    if (!n->is_dir && (ch->mask & (VFS_ATTR_UID | VFS_ATTR_GID)))
        n->sec.mode =
            (uint16_t)(n->sec.mode & ~(MUPIX_MODE_SETUID | MUPIX_MODE_SETGID));
    spin_unlock(&n->lock);

    acl_put(old);
    return VFS_OK;
}

static int mupixfs_prov_acl_get(prov_node_t *pn, acl_t **out)
{
    struct prov_node *n = pn;
    acl_t *acl;
    uint16_t mode;
    int rc;

    if (!n || !out)
        return -EINVAL;
    *out = NULL;

    spin_lock(&n->lock);
    acl = acl_get(n->sec.acl);
    mode = n->sec.mode;
    spin_unlock(&n->lock);

    if (acl)
    {
        *out = acl;
        return 0;
    }
    rc = acl_from_mode(mode, out);
    return rc;
}

static int mupixfs_prov_acl_set(prov_node_t *pn, const acl_t *acl,
                                const cred_t *c)
{
    struct prov_node *n = pn;
    acl_t *copy;
    acl_t *old;

    (void)c;
    if (!n || !acl)
        return -EINVAL;

    copy = acl_clone(acl);
    if (!copy)
        return -ENOMEM;

    spin_lock(&n->lock);
    old = n->sec.acl;
    n->sec.acl = copy;
    n->sec.mode = acl_mode_sync(copy, n->sec.mode);
    spin_unlock(&n->lock);

    acl_put(old);
    return 0;
}

static int mupixfs_prov_acl_delete(prov_node_t *pn, const cred_t *c)
{
    struct prov_node *n = pn;
    acl_t *old;

    (void)c;
    if (!n)
        return -EINVAL;

    spin_lock(&n->lock);
    old = n->sec.acl;
    n->sec.acl = NULL;
    spin_unlock(&n->lock);

    acl_put(old);
    return 0;
}

static const vfs_provider_ops_t mupixfs_provider_ops = {
    .security = mupixfs_prov_security,
    .lookup = mupixfs_prov_lookup,
    .create = NULL,     /* read-only initrd */
    .mkdir = NULL,      /* read-only initrd */
    .unlink = NULL,     /* read-only initrd */
    .rmdir = NULL,      /* read-only initrd */
    .rename = NULL,     /* read-only initrd */
    .link = NULL,       /* read-only initrd */
    .open = mupixfs_prov_open,
    .release = mupixfs_prov_release,
    .read = mupixfs_prov_read,
    .write = NULL,      /* read-only initrd */
    .readdir = mupixfs_prov_readdir,
    .stat = mupixfs_prov_stat,
    .setattr = mupixfs_prov_setattr,
    .acl_get = mupixfs_prov_acl_get,
    .acl_set = mupixfs_prov_acl_set,
    .acl_delete = mupixfs_prov_acl_delete,
    .ctl = NULL,
    .poll = NULL,
};

/* ------------------------------------------------------------------ */
/* Mount lifecycle                                                    */
/* ------------------------------------------------------------------ */

static void mupixfs_vfs_destroy_super(mount_t *m)
{
    mupixfs_cache_t *cache;

    if (!m)
        return;
    cache = (mupixfs_cache_t *)m->provider_data;
    if (!cache)
        return;

    for (uint32_t i = 0; i < cache->count; i++)
        mupixfs_node_free(cache->files[i]);
    kfree(cache->files);

    while (cache->dirs)
    {
        struct prov_node *next = cache->dirs->next;

        mupixfs_node_free(cache->dirs);
        cache->dirs = next;
    }
    kfree(cache);
    m->provider_data = NULL;
}

static const vfs_super_ops_t mupixfs_super_ops = {
    .destroy_inode = NULL, /* provider nodes are owned by the mount cache */
    .destroy_super = mupixfs_vfs_destroy_super,
};

static int mupixfs_vfs_mount(mount_t *m, void *dev)
{
    mupixfs_cache_t *cache;
    struct prov_node *root;
    const char *prefix = dev;

    if (!m)
        return VFS_ERR_INVALID;
    if (!header || !entries)
        return VFS_ERR_NO_MOUNT;

    cache = (mupixfs_cache_t *)kmalloc(sizeof(*cache));
    if (!cache)
        return VFS_ERR_NO_MEMORY;
    memset(cache, 0, sizeof(*cache));
    cache->count = header->num_files + 1;
    cache->files = (struct prov_node **)
        kmalloc(cache->count * sizeof(*cache->files));
    if (!cache->files)
    {
        kfree(cache);
        return VFS_ERR_NO_MEMORY;
    }
    memset(cache->files, 0, cache->count * sizeof(*cache->files));
    cache->lock = (spinlock_t)SPINLOCK_INIT;

    m->provider_data = cache;
    m->pops = &mupixfs_provider_ops;
    m->ops = &mupixfs_super_ops;

    /*
     * @dev selects the subtree exposed at the mount point: NULL is the
     * whole initrd ("/"), a string mounts that directory ("usr" -> the
     * initrd's /usr at the target).  The node cache is per mount, so the
     * same entry can appear under two mounts without sharing metadata.
     */
    root = mupixfs_dir_cached(m, prefix ? prefix : "");
    if (!root)
    {
        mupixfs_vfs_destroy_super(m);
        return VFS_ERR_NO_MEMORY;
    }
    /*
     * The root is a directory node and therefore owned by the directory
     * cache chain (cache->dirs); files[0] stays empty so destroy_super
     * does not free it twice.
     */
    m->root = vfs_provider_inode(m, root);
    if (!m->root)
    {
        mupixfs_vfs_destroy_super(m);
        return VFS_ERR_NO_MEMORY;
    }
    return VFS_OK;
}

const vfs_fs_type_t mupixfs_fs_type = {
    .name = "mupixfs",
    .mount = mupixfs_vfs_mount,
};
