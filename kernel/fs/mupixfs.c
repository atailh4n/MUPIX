// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/fs.h>
#include <kernel/mupixfs_vfs.h>
#include <kernel/vfs.h>
#include <kernel/kmalloc.h>
#include <string.h>
#include <kernel/console.h>
#include <stdlib.h>
#include <kernel/types.h>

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

void mupixfs_init(void *mmap_addr)
{
    struct mupixfs_header *hdr;
    uint32_t max_entries;

    mupixfs_base = NULL;
    header = NULL;
    entries = NULL;

    if (!mmap_addr)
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

    if (hdr->image_size < sizeof(struct mupixfs_header))
    {
        console_puts("[ERR]: MUPIXFS truncated header\n");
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
/* VFS adapter                                                        */
/* ------------------------------------------------------------------ */

/*
 * A flat root directory: ino 0 is the root, ino i + 1 is initrd entry i.
 * Inode data is unused (entries are static), so destroy_inode has nothing
 * to release beyond the struct the VFS frees itself.
 *
 * SMP: the initrd is immutable after boot and this adapter keeps no
 * mutable private state, so its inode operations need no locks of their
 * own.  The VFS still holds the file lock around reads (offset) and the
 * inode lock around the operation; that is harmless and keeps the
 * contract uniform.
 */

static vfs_inode_t *mupixfs_vfs_inode(vfs_super_t *sb, uint32_t ino,
                                      vfs_node_type_t type, uint32_t size)
{
    vfs_inode_t *inode = kmalloc(sizeof(*inode));

    if (!inode)
        return NULL;

    memset(inode, 0, sizeof(*inode));
    inode->ino = ino;
    inode->type = type;
    inode->size = size;
    /* The initrd is root-owned and read-only: dirs 0555, files 0444. */
    inode->uid = 0;
    inode->gid = 0;
    inode->mode = (type == VFS_DIR) ? 0555u : 0444u;
    inode->nlink = 1;
    inode->refcount = 1;
    inode->sb = sb;
    inode->ops = NULL; /* filled by the caller */
    inode->data = NULL;
    vfs_super_inode_added(sb);
    return inode;
}

static int mupixfs_vfs_lookup(vfs_inode_t *dir, const char *name,
                              vfs_inode_t **out)
{
    vfs_inode_t *inode;

    if (!dir || !name || !out)
        return VFS_ERR_INVALID;
    if (dir->type != VFS_DIR || dir->ino != 0)
        return VFS_ERR_NOT_DIR;
    if (!header || !entries)
        return VFS_ERR_NO_MOUNT;

    for (uint32_t i = 0; i < header->num_files; i++)
    {
        if (!mupixfs_name_eq(&entries[i], name))
            continue;

        inode = mupixfs_vfs_inode(dir->sb, i + 1, VFS_FILE, entries[i].size);
        if (!inode)
            return VFS_ERR_NO_MEMORY;
        inode->ops = dir->ops;
        *out = inode;
        return VFS_OK;
    }

    return VFS_ERR_NOT_FOUND;
}

static int mupixfs_vfs_readdir(vfs_inode_t *dir, uint32_t index, char *name,
                               size_t cap, uint32_t *ino)
{
    size_t len;

    if (!dir || !name || !ino)
        return VFS_ERR_INVALID;
    if (dir->type != VFS_DIR || dir->ino != 0)
        return VFS_ERR_NOT_DIR;
    if (!header || !entries)
        return VFS_ERR_NO_MOUNT;
    if (index >= header->num_files)
        return VFS_ERR_NOT_FOUND;

    len = mupixfs_entry_namelen(&entries[index]);
    if (len + 1 > cap)
        return VFS_ERR_NAME;

    memcpy(name, entries[index].name, len);
    name[len] = '\0';
    *ino = index + 1;
    return VFS_OK;
}

static int mupixfs_vfs_read(vfs_inode_t *inode, void *buf, size_t len,
                            uint32_t pos, size_t *done)
{
    struct mupixfs_entry *entry;
    size_t want;

    if (!inode || !buf || !done)
        return VFS_ERR_INVALID;

    *done = 0;
    if (inode->type != VFS_FILE || inode->ino == 0)
        return VFS_ERR_IS_DIR;
    if (!header || inode->ino > header->num_files)
        return VFS_ERR_INVALID;

    entry = &entries[inode->ino - 1];
    if (!mupixfs_entry_valid(entry))
        return VFS_ERR_IO;
    if (pos >= entry->size || len == 0)
        return VFS_OK;

    want = entry->size - pos;
    if (want > len)
        want = len;

    memcpy(buf, (uint8_t *)mupixfs_base + entry->offset + pos, want);
    *done = want;
    return VFS_OK;
}

static int mupixfs_vfs_stat(vfs_inode_t *inode, vfs_stat_t *out)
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

static const vfs_inode_ops_t mupixfs_vfs_inode_ops = {
    .lookup = mupixfs_vfs_lookup,
    .readdir = mupixfs_vfs_readdir,
    .read = mupixfs_vfs_read,
    .write = NULL,      /* read-only initrd */
    .stat = mupixfs_vfs_stat,
    .create = NULL,     /* read-only initrd: VFS returns READ_ONLY */
    .unlink = NULL,     /* read-only initrd */
    .mkdir = NULL,      /* read-only initrd */
    .truncate = NULL,   /* read-only initrd */
};

static void mupixfs_vfs_destroy_inode(vfs_inode_t *inode)
{
    (void)inode; /* entries are static; the VFS frees the struct */
}

static void mupixfs_vfs_destroy_super(vfs_super_t *sb)
{
    (void)sb; /* nothing private to release */
}

static const vfs_super_ops_t mupixfs_vfs_super_ops = {
    .destroy_inode = mupixfs_vfs_destroy_inode,
    .destroy_super = mupixfs_vfs_destroy_super,
};

static int mupixfs_vfs_mount(vfs_super_t *sb, block_device_t *dev)
{
    vfs_inode_t *root;

    (void)dev;

    if (!sb)
        return VFS_ERR_INVALID;
    if (!header || !entries)
        return VFS_ERR_NO_MOUNT;

    root = mupixfs_vfs_inode(sb, 0, VFS_DIR, 0);
    if (!root)
        return VFS_ERR_NO_MEMORY;
    root->ops = &mupixfs_vfs_inode_ops;

    sb->root = root;
    sb->ops = &mupixfs_vfs_super_ops;
    sb->data = NULL;
    return VFS_OK;
}

const vfs_fs_type_t mupixfs_fs_type = {
    .name = "mupixfs",
    .mount = mupixfs_vfs_mount,
};
