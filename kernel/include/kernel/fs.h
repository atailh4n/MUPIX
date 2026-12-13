#ifndef _KERNEL_FS_H
#define _KERNEL_FS_H

#include <stdint.h>
#include <stddef.h>
#include <kernel/types.h>
#include <kernel/object.h>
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
 * Read-only file object over an initrd file.  The body borrows the
 * initrd bytes (owned by the boot image), so destroying the object frees
 * nothing.  pos is the shared read offset: fork duplicates handles to
 * the same object and therefore shares the offset.
 */
typedef struct mupixfs_file
{
    const unsigned char *data;
    size_t size;
    size_t pos;
} mupixfs_file_t;

/* Open an initrd file as an object.  Returns a referenced object or NULL. */
object_header_t *mupixfs_open_file(const char *path);

/* The file object's type descriptor (for type checks at syscall entry). */
object_type_t *mupixfs_file_type(void);

/*
 * VFS adapter: the initrd as a single root directory holding every entry.
 * The adapter lives in mupixfs.c because it reads the same static initrd
 * state (header/entries/base) that the parser owns; a companion file would
 * only need accessors back into this one.
 */
extern const vfs_fs_type_t mupixfs_fs_type;

#endif
