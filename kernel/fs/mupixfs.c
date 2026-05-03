#include <kernel/fs.h>
#include <string.h>
#include <arch/vga.h>
#include <kernel/tty.h>
#include <stdlib.h>

static void *mupixfs_base = NULL;
static struct mupixfs_header *header = NULL;
static struct mupixfs_entry *entries = NULL;

void mupixfs_init(void *mmap_addr)
{
    mupixfs_base = mmap_addr;
    header = (struct mupixfs_header *)mmap_addr;

    // Magic contrrol (null terminator is not included as we searching for MFF1)
    if (memcmp(header->magic, MUPIXFS_MAGIC, 4))
    {
        kprint("[ERR]: MUPIXFS magic mismatch.", RED, 1);
        kprint("Found instead: ", RED, 0);
        kprint_hex(*(uint32_t *)header->magic, WHITE_COLOR);
        kprint(header->magic, YELLOW, 0);
        kprint("", BLACK, 1);
        return;
    }

    // sizeof(struct mupixfs_header) = 12 bytes (4 magic + 4 num_files + 4 image_size)
    entries = (struct mupixfs_entry *)((uint8_t *)mmap_addr + sizeof(struct mupixfs_header));

    kprint("[OK] fs init", GREEN, 1);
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
                kprint("MUPIXFS: File boundary overflow", RED, 1);
                return NULL;
            }
            if (size)
                *size = entries[i].size;
            return (void *)(base + entries[i].offset);
        }
    }

    return NULL;
}
