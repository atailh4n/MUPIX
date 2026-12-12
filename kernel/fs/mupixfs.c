#include <kernel/fs.h>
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
