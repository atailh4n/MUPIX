#include <kernel/fat32.h>
#include <kernel/kmalloc.h>
#include <kernel/vfs.h>

#include <string.h>

/**
 * VFS adapter for the read-only FAT32 core.
 *
 * This is a companion file rather than part of fat32.c: the core stays a
 * pure on-disk parser with no VFS types, and the adapter is written only
 * against its public cluster-level API (fat32_lookup_in, fat32_readdir_in,
 * fat32_open_at/fat32_read).  The volume is mounted by the adapter into
 * kmalloc'd storage owned by the superblock; there is no second, static
 * boot volume, so a disk can never be mounted twice.
 */

#define FAT32_ATTR_DIRECTORY 0x10u

/* Per-inode private state. */
typedef struct fat32_vfs_inode_data {
    fat32_volume_t *volume;
    uint32_t first_cluster;
    uint32_t size;
    uint8_t attributes;

    /*
     * Sequential-read hint: the cluster that contains last_pos.  It is
     * never authoritative -- a read only uses it when the requested
     * position matches exactly, and any mismatch falls back to
     * fat32_open_at().  Two descriptors on this inode may evict each
     * other's hint; that costs a re-walk, never correctness.  The hint
     * lives in this inode's private data, so it can never be used for
     * another file.
     */
    uint32_t last_pos;
    uint32_t last_cluster;
    uint32_t last_index;
    bool last_valid;
} fat32_vfs_inode_data_t;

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
    case FAT32_ERR_NOT_FAT32:
    case FAT32_ERR_CORRUPT:
    case FAT32_ERR_CLUSTER:
    default:
        /* Bad geometry or a broken chain is an I/O-level failure here. */
        return VFS_ERR_IO;
    }
}

static vfs_inode_t *fat32_vfs_make_inode(vfs_super_t *sb, uint32_t cluster,
                                         uint32_t size, uint8_t attributes,
                                         uint32_t ino)
{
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
    data->volume = sb->data;
    data->first_cluster = cluster;
    data->size = size;
    data->attributes = attributes;

    inode->ino = ino;
    inode->type = (attributes & FAT32_ATTR_DIRECTORY) ? VFS_DIR : VFS_FILE;
    inode->size = size;
    inode->mode = (inode->type == VFS_DIR) ? 0555u : 0444u;
    inode->nlink = 1;
    inode->refcount = 1;
    inode->sb = sb;
    inode->ops = NULL; /* set by the caller */
    inode->data = data;
    return inode;
}

static int fat32_vfs_lookup(vfs_inode_t *dir, const char *name,
                            vfs_inode_t **out)
{
    fat32_vfs_inode_data_t *dd;
    fat32_dir_entry_t entry;
    vfs_inode_t *inode;
    int rc;

    if (!dir || !name || !out)
        return VFS_ERR_INVALID;
    if (dir->type != VFS_DIR)
        return VFS_ERR_NOT_DIR;

    dd = dir->data;
    if (!dd || !dd->volume)
        return VFS_ERR_INVALID;

    rc = fat32_lookup_in(dd->volume, dd->first_cluster, name, &entry);
    if (rc != FAT32_OK)
        return fat32_vfs_status(rc);

    inode = fat32_vfs_make_inode(dir->sb, entry.first_cluster, entry.size,
                                entry.attributes, entry.first_cluster);
    if (!inode)
        return VFS_ERR_NO_MEMORY;

    inode->ops = dir->ops;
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
    .write = NULL,      /* read-only */
    .stat = fat32_vfs_stat,
    .create = NULL,     /* next phase */
    .unlink = NULL,     /* next phase */
    .mkdir = NULL,      /* next phase */
};

static void fat32_vfs_destroy_inode(vfs_inode_t *inode)
{
    if (inode)
        kfree(inode->data); /* the VFS frees the inode struct itself */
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
    fat32_volume_t *volume;
    vfs_inode_t *root;
    int rc;

    if (!sb || !dev)
        return VFS_ERR_INVALID;

    volume = kmalloc(sizeof(*volume));
    if (!volume)
        return VFS_ERR_NO_MEMORY;

    rc = fat32_mount(volume, dev);
    if (rc != FAT32_OK)
    {
        kfree(volume);
        return fat32_vfs_status(rc);
    }

    /* The root inode borrows the volume from the superblock. */
    sb->data = volume;
    root = fat32_vfs_make_inode(sb, volume->root_cluster, 0,
                                FAT32_ATTR_DIRECTORY, volume->root_cluster);
    if (!root)
    {
        sb->data = NULL;
        kfree(volume);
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
