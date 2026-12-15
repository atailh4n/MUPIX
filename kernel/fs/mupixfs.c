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
