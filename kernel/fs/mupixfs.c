#include <kernel/fs.h>
#include <kernel/kmalloc.h>
#include <string.h>
#include <arch/vga.h>
#include <kernel/console.h>
#include <stdlib.h>
#include <kernel/types.h>

static void *mupixfs_base = NULL;
static struct mupixfs_header *header = NULL;
static struct mupixfs_entry *entries = NULL;

void mupixfs_init(void *mmap_addr)
{
    mupixfs_base = (void *)mmap_addr;
    header = (struct mupixfs_header *)mmap_addr;

    // Magic control (null terminator is not included as we're searching for MFF1)
    if (memcmp(header->magic, MUPIXFS_MAGIC, 4))
    {
        vga_clear_screen();
        console_puts("[ERR]: MUPIXFS magic mismatch."); console_putc('\n');
        console_puts("Found instead: ");
        console_put_hex(*(uint32_t *)header->magic);
        console_puts(header->magic);
        console_puts(""); console_putc('\n');
        return;
    }

    // sizeof(struct mupixfs_header) = 12 bytes (4 magic + 4 num_files + 4 image_size)
    entries = (struct mupixfs_entry *)((uint8_t *)mmap_addr + sizeof(struct mupixfs_header));

    console_puts("[OK] initramfs init\n");
}

void *mupixfs_load_file(const char *name, size_t *size)
{
    if (!header)
        return NULL;

    uint8_t *base = (uint8_t *)mupixfs_base;

    for (uint32_t i = 0; i < header->num_files; i++)
    {
        if (strcmp(entries[i].name, name) == 0)
        {
            // Security check: ensure the file data is within the image
            if (entries[i].offset + entries[i].size > header->image_size)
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

/*
 * File object type.  The body only borrows the initrd bytes, which live
 * for the whole boot, so destroy() has nothing to release.
 */
static void mupixfs_file_destroy(object_header_t *object)
{
    (void)object;
}

static object_type_t mupixfs_file_object_type = {
    .name = "mupixfs_file",
    .parse = NULL,          /* a file cannot contain a path */
    .destroy = mupixfs_file_destroy,
};

object_header_t *mupixfs_open_file(const char *path)
{
    size_t size = 0;
    const unsigned char *data = mupixfs_load_file(path, &size);

    if (!data)
        return NULL;

    /* Default security: owner 0, mode ALL (real credentials come later). */
    object_header_t *object = object_create(&mupixfs_file_object_type,
                                            sizeof(mupixfs_file_t), NULL);
    if (!object)
        return NULL;

    mupixfs_file_t *file = object_body(object);
    file->data = data;
    file->size = size;
    file->pos = 0;

    return object;
}

object_type_t *mupixfs_file_type(void)
{
    return &mupixfs_file_object_type;
}

/* ------------------------------------------------------------------ */
/* VFS adapter                                                        */
/* ------------------------------------------------------------------ */

/*
 * A flat root directory: ino 0 is the root, ino i + 1 is initrd entry i.
 * Inode data is unused (entries are static), so destroy_inode has nothing
 * to release beyond the struct the VFS frees itself.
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
    inode->mode = (type == VFS_DIR) ? 0555u : 0444u;
    inode->nlink = 1;
    inode->refcount = 1;
    inode->sb = sb;
    inode->ops = NULL; /* filled by the caller */
    inode->data = NULL;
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
        if (strcmp(entries[i].name, name) != 0)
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

    len = strlen(entries[index].name);
    if (len + 1 > cap)
        return VFS_ERR_NAME;

    memcpy(name, entries[index].name, len + 1);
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
    if ((uint64_t)entry->offset + entry->size > header->image_size)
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
    .create = NULL,     /* next phase */
    .unlink = NULL,     /* next phase */
    .mkdir = NULL,      /* next phase */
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
