// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/fat32.h>
#include <kernel/fat32_vfs.h>
#include <kernel/kmalloc.h>
#include <kernel/vfs.h>

#include <string.h>

/**
 * VFS adapter for the FAT32 core (read and write).
 *
 * This is a companion file rather than part of fat32.c: the core stays a
 * pure on-disk parser with no VFS types, and the adapter is written only
 * against its public cluster-level API (fat32_lookup_in, fat32_readdir_in,
 * fat32_open_at/fat32_read and the writable entry points).  The volume is
 * mounted by the adapter into kmalloc'd storage owned by the superblock;
 * there is no second, static boot volume, so a disk can never be mounted
 * twice.
 */

#define FAT32_ATTR_READ_ONLY 0x01u
#define FAT32_ATTR_DIRECTORY 0x10u
#define FAT32_ATTR_ARCHIVE   0x20u

/*
 * Permission policy for a mounted FAT32 volume (no on-disk ownership):
 * every inode belongs to root (uid 0 / gid 0).  Directories are 0755 and
 * files 0644, so anyone may read/traverse but only root may write or
 * create.  The FAT read-only attribute clears the file write bits
 * (0444).  A uid=/gid=/umask= mount option is future work.
 */
#define FAT32_VFS_DIR_MODE  0755u
#define FAT32_VFS_FILE_MODE 0644u
#define FAT32_VFS_RO_MODE   0444u

typedef struct fat32_vfs_inode_data fat32_vfs_inode_data_t;

/* Per-superblock private state: volume + live non-root inode cache. */
typedef struct fat32_vfs_sb {
    fat32_volume_t volume;
    fat32_vfs_inode_data_t *inodes;
} fat32_vfs_sb_t;

/* Per-inode private state. */
struct fat32_vfs_inode_data {
    vfs_inode_t *inode;
    fat32_volume_t *volume;
    uint32_t first_cluster;
    uint32_t size;
    uint8_t attributes;

    /*
     * Location of this inode's 32-byte short directory entry, copied from
     * the lookup/create that produced the inode.  Writes need it to update
     * the on-disk size and first cluster; the root directory has no entry
     * of its own, so entry_valid is false there.
     */
    uint32_t dir_cluster;
    uint32_t entry_offset;
    bool entry_valid;

    /* Per-superblock open-inode cache linkage (protected by sb->lock). */
    fat32_vfs_inode_data_t *next;
    fat32_vfs_inode_data_t *prev;
    bool cached;

    /*
     * Sequential-read hint: the cluster that contains last_pos.  It is
     * never authoritative -- a read only uses it when the requested
     * position matches exactly, and any mismatch falls back to
     * fat32_open_at().  Two descriptors on this inode may evict each
     * other's hint; that costs a re-walk, never correctness.  The hint
     * lives in this inode's private data, so it can never be used for
     * another file.  Any mutation invalidates it.
     */
    uint32_t last_pos;
    uint32_t last_cluster;
    uint32_t last_index;
    bool last_valid;

    /*
     * Sequential-WRITE cursor: the fat32_file_t left by the previous
     * write keeps its cluster position, so appending does not re-walk the
     * chain from the first cluster on every chunk (that made copying a
     * 256 KiB file quadratic).  Used only when the next write starts
     * exactly where the last one ended; any other position reopens.  The
     * VFS inode lock serializes writers on this inode, so the cursor is
     * never shared concurrently; a second descriptor just evicts it.
     */
    fat32_file_t wfile;
    bool wfile_valid;
};

/* Map the FAT32 status codes onto the VFS vocabulary. */
static int fat32_vfs_status(int rc)
{
    switch (rc)
    {
    case FAT32_OK:
        return VFS_OK;
    case FAT32_ERR_INVALID:
        return VFS_ERR_INVALID;
    case FAT32_ERR_IO:
        return VFS_ERR_IO;
    case FAT32_ERR_NOT_FOUND:
        return VFS_ERR_NOT_FOUND;
    case FAT32_ERR_NOT_DIR:
        return VFS_ERR_NOT_DIR;
    case FAT32_ERR_IS_DIR:
        return VFS_ERR_IS_DIR;
    case FAT32_ERR_NAME:
        return VFS_ERR_NAME;
    case FAT32_ERR_TOO_DEEP:
        return VFS_ERR_TOO_DEEP;
    case FAT32_ERR_NO_MEMORY:
        return VFS_ERR_NO_MEMORY;
    case FAT32_ERR_NO_SPACE:
        return VFS_ERR_NO_SPACE;
    case FAT32_ERR_EXISTS:
        return VFS_ERR_EXISTS;
    case FAT32_ERR_NOT_FAT32:
    case FAT32_ERR_CORRUPT:
    case FAT32_ERR_CLUSTER:
    default:
        /* Bad geometry or a broken chain is an I/O-level failure here. */
        return VFS_ERR_IO;
    }
}

/* Caller holds sb->lock.  Returns a REFERENCED cached inode, or NULL. */
static vfs_inode_t *fat32_cache_find_locked(fat32_vfs_sb_t *fsb,
                                            uint32_t dir_cluster,
                                            uint32_t entry_offset)
{
    for (fat32_vfs_inode_data_t *d = fsb->inodes; d; d = d->next)
    {
        if (d->entry_valid && d->dir_cluster == dir_cluster &&
            d->entry_offset == entry_offset)
        {
            if (vfs_inode_try_reference(d->inode))
                return d->inode;
        }
    }
    return NULL;
}

/* Caller holds sb->lock. */
static void fat32_cache_insert_locked(fat32_vfs_sb_t *fsb,
                                      fat32_vfs_inode_data_t *data)
{
    data->prev = NULL;
    data->next = fsb->inodes;
    if (fsb->inodes)
        fsb->inodes->prev = data;
    fsb->inodes = data;
    data->cached = true;
}

/* Caller holds sb->lock. */
static void fat32_cache_remove_locked(fat32_vfs_sb_t *fsb,
                                      fat32_vfs_inode_data_t *data)
{
    if (!data->cached)
        return;
    if (data->prev)
        data->prev->next = data->next;
    else
        fsb->inodes = data->next;
    if (data->next)
        data->next->prev = data->prev;
    data->next = NULL;
    data->prev = NULL;
    data->cached = false;
}

/*
 * Build an inode from a directory entry.  @has_entry is false only for the
 * mount root, which has no short entry of its own.
 */
static vfs_inode_t *fat32_vfs_make_inode(vfs_super_t *sb,
                                        const fat32_dir_entry_t *entry,
                                        bool has_entry, uint32_t ino)
{
    fat32_vfs_sb_t *fsb = sb->data;
    vfs_inode_t *inode;
    fat32_vfs_inode_data_t *data;

    inode = kmalloc(sizeof(*inode));
    data = kmalloc(sizeof(*data));
    if (!inode || !data)
    {
        kfree(inode);
        kfree(data);
        return NULL;
    }

    memset(inode, 0, sizeof(*inode));
    memset(data, 0, sizeof(*data));
    data->inode = inode;
    data->volume = &fsb->volume;
    data->first_cluster = entry->first_cluster;
    data->size = entry->size;
    data->attributes = entry->attributes;
    data->dir_cluster = entry->dir_cluster;
    data->entry_offset = entry->entry_offset;
    data->entry_valid = has_entry;

    inode->ino = ino;
    inode->type = (entry->attributes & FAT32_ATTR_DIRECTORY) ? VFS_DIR
                                                             : VFS_FILE;
    inode->size = entry->size;
    inode->uid = 0;
    inode->gid = 0;
    if (inode->type == VFS_DIR)
        inode->mode = FAT32_VFS_DIR_MODE;
    else if (entry->attributes & FAT32_ATTR_READ_ONLY)
        inode->mode = FAT32_VFS_RO_MODE;
    else
        inode->mode = FAT32_VFS_FILE_MODE;
    inode->nlink = 1;
    inode->refcount = 1;
    inode->sb = sb;
    inode->ops = NULL; /* set by the caller */
    inode->data = data;
    vfs_super_inode_added(sb);
    return inode;
}

/* Rebuild the on-disk entry description from the inode's private state. */
static int fat32_vfs_entry(const vfs_inode_t *inode, fat32_dir_entry_t *entry)
{
    const fat32_vfs_inode_data_t *data = inode->data;

    if (!data || !data->volume || !data->entry_valid)
        return VFS_ERR_INVALID;

    memset(entry, 0, sizeof(*entry));
    entry->attributes = data->attributes;
    entry->first_cluster = data->first_cluster;
    entry->size = data->size;
    entry->dir_cluster = data->dir_cluster;
    entry->entry_offset = data->entry_offset;
    return VFS_OK;
}

static int fat32_vfs_lookup(vfs_inode_t *dir, const char *name,
                            vfs_inode_t **out)
{
    fat32_vfs_sb_t *fsb;
    fat32_vfs_inode_data_t *dd;
    fat32_dir_entry_t entry;
    vfs_inode_t *inode;
    vfs_inode_t *cached;
    int rc;

    if (!dir || !name || !out)
        return VFS_ERR_INVALID;
    if (dir->type != VFS_DIR)
        return VFS_ERR_NOT_DIR;

    dd = dir->data;
    fsb = dir->sb ? dir->sb->data : NULL;
    if (!dd || !dd->volume || !fsb)
        return VFS_ERR_INVALID;

    spin_lock(&dir->sb->lock);
    rc = fat32_lookup_in(dd->volume, dd->first_cluster, name, &entry);
    if (rc != FAT32_OK)
    {
        spin_unlock(&dir->sb->lock);
        return fat32_vfs_status(rc);
    }

    cached = fat32_cache_find_locked(fsb, entry.dir_cluster,
                                     entry.entry_offset);
    if (cached)
    {
        spin_unlock(&dir->sb->lock);
        *out = cached;
        return VFS_OK;
    }
    spin_unlock(&dir->sb->lock);

    inode = fat32_vfs_make_inode(dir->sb, &entry, true, entry.first_cluster);
    if (!inode)
        return VFS_ERR_NO_MEMORY;
    inode->ops = dir->ops;

    spin_lock(&dir->sb->lock);
    cached = fat32_cache_find_locked(fsb, entry.dir_cluster,
                                     entry.entry_offset);
    if (cached)
    {
        spin_unlock(&dir->sb->lock);
        vfs_inode_dereference(inode);
        *out = cached;
        return VFS_OK;
    }
    fat32_cache_insert_locked(fsb, inode->data);
    spin_unlock(&dir->sb->lock);

    *out = inode;
    return VFS_OK;
}

static int fat32_vfs_readdir(vfs_inode_t *dir, uint32_t index, char *name,
                             size_t cap, uint32_t *ino)
{
    fat32_vfs_inode_data_t *dd;
    fat32_dir_entry_t entry;
    size_t len;
    int rc;

    if (!dir || !name || !ino)
        return VFS_ERR_INVALID;
    if (dir->type != VFS_DIR)
        return VFS_ERR_NOT_DIR;

    dd = dir->data;
    if (!dd || !dd->volume)
        return VFS_ERR_INVALID;

    rc = fat32_readdir_in(dd->volume, dd->first_cluster, index, &entry);
    if (rc != FAT32_OK)
        return fat32_vfs_status(rc);

    len = strlen(entry.name);
    if (len + 1 > cap)
        return VFS_ERR_NAME;

    memcpy(name, entry.name, len + 1);
    *ino = entry.first_cluster;
    return VFS_OK;
}

static int fat32_vfs_read(vfs_inode_t *inode, void *buf, size_t len,
                          uint32_t pos, size_t *done)
{
    fat32_vfs_inode_data_t *data;
    fat32_file_t file;
    int rc;

    if (!inode || !buf || !done)
        return VFS_ERR_INVALID;

    *done = 0;
    if (inode->type != VFS_FILE)
        return VFS_ERR_IS_DIR;

    data = inode->data;
    if (!data || !data->volume)
        return VFS_ERR_INVALID;

    if (data->last_valid && pos == data->last_pos)
    {
        memset(&file, 0, sizeof(file));
        file.volume = data->volume;
        file.first_cluster = data->first_cluster;
        file.size = data->size;
        file.pos = pos;
        file.cluster = data->last_cluster;
        file.cluster_index = data->last_index;
    }
    else
    {
        data->last_valid = false;
        rc = fat32_open_at(data->volume, data->first_cluster, data->size, pos,
                           &file);
        if (rc != FAT32_OK)
            return fat32_vfs_status(rc);
    }

    rc = fat32_read(&file, buf, len, done);
    if (rc != FAT32_OK)
    {
        data->last_valid = false;
        return fat32_vfs_status(rc);
    }

    /*
     * Refresh the hint for the next sequential read.  A read ending
     * mid-cluster continues in file.cluster; one ending exactly on a
     * boundary needs the successor, which fat32_read() did not consume.
     */
    data->last_valid = false;
    if (*done > 0)
    {
        const uint32_t next_pos = pos + (uint32_t)*done;

        if (next_pos < data->size)
        {
            if ((next_pos % data->volume->cluster_bytes) != 0)
            {
                data->last_pos = next_pos;
                data->last_cluster = file.cluster;
                data->last_index = file.cluster_index;
                data->last_valid = true;
            }
            else
            {
                uint32_t next_cluster = 0;
                bool end = false;

                if (fat32_chain_next(data->volume, file.cluster,
                                     &next_cluster, &end) == FAT32_OK &&
                    !end)
                {
                    data->last_pos = next_pos;
                    data->last_cluster = next_cluster;
                    data->last_index = file.cluster_index + 1;
                    data->last_valid = true;
                }
            }
        }
    }

    return VFS_OK;
}

static int fat32_vfs_write(vfs_inode_t *inode, const void *buf, size_t len,
                           uint32_t pos, size_t *done)
{
    fat32_vfs_inode_data_t *data;
    fat32_dir_entry_t entry;
    fat32_file_t file;
    int rc;

    if (!inode || !buf || !done)
        return VFS_ERR_INVALID;

    *done = 0;
    if (inode->type != VFS_FILE)
        return VFS_ERR_IS_DIR;

    data = inode->data;
    if (!data || !data->volume)
        return VFS_ERR_INVALID;

    rc = fat32_vfs_entry(inode, &entry);
    if (rc != VFS_OK)
        return rc;

    /*
     * The super lock serializes every on-disk mutation of this volume:
     * opening the entry and writing it must be one atomic step against a
     * concurrent unlink/truncate of the same name.  The inode lock (held
     * by the VFS above us) already serializes operations on this inode.
     */
    spin_lock(&inode->sb->lock);

    if (data->wfile_valid && data->wfile.pos == pos &&
        data->wfile.size == data->size &&
        data->wfile.first_cluster == data->first_cluster)
    {
        /* Continue the previous write: no chain walk from the start. */
        file = data->wfile;
    }
    else
    {
        data->wfile_valid = false;
        rc = fat32_open_entry(data->volume, &entry, &file);
        if (rc != FAT32_OK)
        {
            spin_unlock(&inode->sb->lock);
            return fat32_vfs_status(rc);
        }
        file.pos = pos;
    }

    /*
     * fat32_write() flushes the short entry itself and reports the bytes
     * actually written.  The inode is updated from the cursor even on a
     * partial failure, so the size the VFS reports always matches what is
     * on disk (never the requested length).
     */
    rc = fat32_write(&file, buf, len, done);
    spin_unlock(&inode->sb->lock);

    data->first_cluster = file.first_cluster;
    data->size = file.size;
    inode->size = file.size;
    data->last_valid = false;

    /* Keep the cursor only when the write really advanced it. */
    if (rc == FAT32_OK)
    {
        data->wfile = file;
        data->wfile_valid = true;
    }
    else
    {
        data->wfile_valid = false;
    }

    return fat32_vfs_status(rc);
}

static int fat32_vfs_truncate(vfs_inode_t *inode)
{
    fat32_vfs_inode_data_t *data;
    fat32_dir_entry_t entry;
    int rc;

    if (!inode)
        return VFS_ERR_INVALID;
    if (inode->type != VFS_FILE)
        return VFS_ERR_IS_DIR;

    data = inode->data;
    if (!data || !data->volume)
        return VFS_ERR_INVALID;

    rc = fat32_vfs_entry(inode, &entry);
    if (rc != VFS_OK)
        return rc;

    spin_lock(&inode->sb->lock);
    rc = fat32_truncate(data->volume, &entry);
    spin_unlock(&inode->sb->lock);
    if (rc != FAT32_OK)
        return fat32_vfs_status(rc);

    data->first_cluster = entry.first_cluster;
    data->size = entry.size;
    inode->size = entry.size;
    data->last_valid = false;
    data->wfile_valid = false;
    return VFS_OK;
}

static int fat32_vfs_create(vfs_inode_t *dir, const char *name,
                            uint32_t mode, vfs_inode_t **out)
{
    fat32_vfs_sb_t *fsb;
    fat32_vfs_inode_data_t *dd;
    fat32_dir_entry_t entry;
    vfs_inode_t *inode;
    int rc;

    (void)mode; /* FAT32 has no permission bits */
    if (!dir || !name || !out)
        return VFS_ERR_INVALID;
    if (dir->type != VFS_DIR)
        return VFS_ERR_NOT_DIR;

    dd = dir->data;
    fsb = dir->sb ? dir->sb->data : NULL;
    if (!dd || !dd->volume || !fsb)
        return VFS_ERR_INVALID;

    /* Directory mutation: one writer on this volume at a time. */
    spin_lock(&dir->sb->lock);
    rc = fat32_create(dd->volume, dd->first_cluster, name,
                      FAT32_ATTR_ARCHIVE, &entry);
    spin_unlock(&dir->sb->lock);
    if (rc != FAT32_OK)
        return fat32_vfs_status(rc);

    inode = fat32_vfs_make_inode(dir->sb, &entry, true, entry.first_cluster);
    if (!inode)
    {
        /* Roll back the on-disk entry so a failed open leaves no file. */
        spin_lock(&dir->sb->lock);
        fat32_unlink(dd->volume, dd->first_cluster, name);
        spin_unlock(&dir->sb->lock);
        return VFS_ERR_NO_MEMORY;
    }

    inode->ops = dir->ops;
    spin_lock(&dir->sb->lock);
    fat32_cache_insert_locked(fsb, inode->data);
    spin_unlock(&dir->sb->lock);

    *out = inode;
    return VFS_OK;
}

static int fat32_vfs_mkdir(vfs_inode_t *dir, const char *name,
                           uint32_t mode, vfs_inode_t **out)
{
    fat32_vfs_sb_t *fsb;
    fat32_vfs_inode_data_t *dd;
    fat32_dir_entry_t entry;
    vfs_inode_t *inode;
    int rc;

    (void)mode; /* FAT32 has no permission bits */
    if (!dir || !name || !out)
        return VFS_ERR_INVALID;
    if (dir->type != VFS_DIR)
        return VFS_ERR_NOT_DIR;

    dd = dir->data;
    fsb = dir->sb ? dir->sb->data : NULL;
    if (!dd || !dd->volume || !fsb)
        return VFS_ERR_INVALID;

    spin_lock(&dir->sb->lock);
    rc = fat32_mkdir(dd->volume, dd->first_cluster, name, &entry);
    spin_unlock(&dir->sb->lock);
    if (rc != FAT32_OK)
        return fat32_vfs_status(rc);

    inode = fat32_vfs_make_inode(dir->sb, &entry, true, entry.first_cluster);
    if (!inode)
        return VFS_ERR_NO_MEMORY;

    inode->ops = dir->ops;
    spin_lock(&dir->sb->lock);
    fat32_cache_insert_locked(fsb, inode->data);
    spin_unlock(&dir->sb->lock);

    *out = inode;
    return VFS_OK;
}

/*
 * unlink removes files only.  There is no rmdir or recursive delete in
 * this phase, so a directory is rejected with VFS_ERR_INVALID (the FAT32
 * core itself would return FAT32_ERR_IS_DIR).  Refuse to unlink a file
 * that is currently open so clusters are never freed under active handles.
 */
static int fat32_vfs_unlink(vfs_inode_t *dir, const char *name)
{
    fat32_vfs_sb_t *fsb;
    fat32_vfs_inode_data_t *dd;
    fat32_dir_entry_t entry;
    int rc;

    if (!dir || !name)
        return VFS_ERR_INVALID;
    if (dir->type != VFS_DIR)
        return VFS_ERR_NOT_DIR;

    dd = dir->data;
    fsb = dir->sb ? dir->sb->data : NULL;
    if (!dd || !dd->volume || !fsb)
        return VFS_ERR_INVALID;

    spin_lock(&dir->sb->lock);
    rc = fat32_lookup_in(dd->volume, dd->first_cluster, name, &entry);
    if (rc != FAT32_OK)
    {
        spin_unlock(&dir->sb->lock);
        return fat32_vfs_status(rc);
    }
    if (entry.attributes & FAT32_ATTR_DIRECTORY)
    {
        spin_unlock(&dir->sb->lock);
        return VFS_ERR_INVALID;
    }

    for (fat32_vfs_inode_data_t *d = fsb->inodes; d; d = d->next)
    {
        if (d->entry_valid && d->dir_cluster == entry.dir_cluster &&
            d->entry_offset == entry.entry_offset &&
            __atomic_load_n(&d->inode->refcount, __ATOMIC_ACQUIRE) > 0)
        {
            spin_unlock(&dir->sb->lock);
            return VFS_ERR_BUSY;
        }
    }

    rc = fat32_unlink(dd->volume, dd->first_cluster, name);
    spin_unlock(&dir->sb->lock);
    return fat32_vfs_status(rc);
}

static int fat32_vfs_stat(vfs_inode_t *inode, vfs_stat_t *out)
{
    if (!inode || !out)
        return VFS_ERR_INVALID;

    out->ino = inode->ino;
    out->type = inode->type;
    out->size = inode->size;
    out->mode = inode->mode;
    out->nlink = inode->nlink;
    return VFS_OK;
}

static const vfs_inode_ops_t fat32_vfs_inode_ops = {
    .lookup = fat32_vfs_lookup,
    .readdir = fat32_vfs_readdir,
    .read = fat32_vfs_read,
    .write = fat32_vfs_write,
    .stat = fat32_vfs_stat,
    .create = fat32_vfs_create,
    .unlink = fat32_vfs_unlink,
    .mkdir = fat32_vfs_mkdir,
    .truncate = fat32_vfs_truncate,
};

static void fat32_vfs_destroy_inode(vfs_inode_t *inode)
{
    if (!inode)
        return;

    fat32_vfs_inode_data_t *data = inode->data;
    if (data)
    {
        if (data->cached && inode->sb && inode->sb->data)
        {
            spin_lock(&inode->sb->lock);
            fat32_cache_remove_locked(inode->sb->data, data);
            spin_unlock(&inode->sb->lock);
        }
        kfree(data); /* the VFS frees the inode struct itself */
    }
}

static void fat32_vfs_destroy_super(vfs_super_t *sb)
{
    if (sb)
        kfree(sb->data);
}

static const vfs_super_ops_t fat32_vfs_super_ops = {
    .destroy_inode = fat32_vfs_destroy_inode,
    .destroy_super = fat32_vfs_destroy_super,
};

static int fat32_vfs_mount(vfs_super_t *sb, block_device_t *dev)
{
    fat32_vfs_sb_t *fsb;
    fat32_dir_entry_t root_entry;
    vfs_inode_t *root;
    int rc;

    if (!sb || !dev)
        return VFS_ERR_INVALID;

    fsb = kmalloc(sizeof(*fsb));
    if (!fsb)
        return VFS_ERR_NO_MEMORY;
    memset(fsb, 0, sizeof(*fsb));

    rc = fat32_mount(&fsb->volume, dev);
    if (rc != FAT32_OK)
    {
        kfree(fsb);
        return fat32_vfs_status(rc);
    }

    /* The root inode borrows the volume from the superblock. */
    sb->data = fsb;

    memset(&root_entry, 0, sizeof(root_entry));
    root_entry.attributes = FAT32_ATTR_DIRECTORY;
    root_entry.first_cluster = fsb->volume.root_cluster;
    root_entry.dir_cluster = fsb->volume.root_cluster;
    root_entry.entry_offset = 0;

    root = fat32_vfs_make_inode(sb, &root_entry, false,
                                fsb->volume.root_cluster);
    if (!root)
    {
        sb->data = NULL;
        kfree(fsb);
        return VFS_ERR_NO_MEMORY;
    }
    root->ops = &fat32_vfs_inode_ops;

    sb->root = root;
    sb->ops = &fat32_vfs_super_ops;
    return VFS_OK;
}

const vfs_fs_type_t fat32_fs_type = {
    .name = "fat32",
    .mount = fat32_vfs_mount,
};
