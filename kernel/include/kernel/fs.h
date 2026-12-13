#ifndef _KERNEL_FS_H
#define _KERNEL_FS_H

#include <stdint.h>
#include <stddef.h>
#include <kernel/vfs.h>

#define MUPIXFS_MAGIC "MFF1"
#define MUPIXFS_MAX_FILENAME 64

struct mupixfs_header
{
    char magic[4];
    uint32_t num_files;
    uint32_t image_size;
} __attribute__((packed));

struct mupixfs_entry
{
    char name[MUPIXFS_MAX_FILENAME];
    uint32_t offset;
    uint32_t size;
} __attribute__((packed));

void mupixfs_init(void *mmap_addr);
void *mupixfs_load_file(const char *name, size_t *size);

/*
 * VFS adapter: the initrd as a single root directory holding every entry.
 * The adapter lives in mupixfs.c because it reads the same static initrd
 * state (header/entries/base) that the parser owns; a companion file would
 * only need accessors back into this one.
 */
extern const vfs_fs_type_t mupixfs_fs_type;

#endif
