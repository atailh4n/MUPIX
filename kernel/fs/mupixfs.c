#include <kernel/fs.h>
#include <string.h>
#include <arch/vga.h>
#include <stdlib.h>

static void *mupixfs_base = NULL;
static struct mupixfs_header *header = NULL;
static struct mupixfs_entry *entries = NULL;

void mupixfs_init(void *mmap_addr) {
    mupixfs_base = mmap_addr;
    header = (struct mupixfs_header *)mupixfs_base;

    if (header->magic != MUPIXFS_MAGIC) {
        kprint("MUPIXFS: Invalid magic", RED, 1);
        header = NULL;
        return;
    }

    uint8_t *base = (uint8_t *)mupixfs_base;
    entries = (struct mupixfs_entry *)(base + sizeof(struct mupixfs_header));
    kprint("MUPIXFS: Initialized", GREEN, 1);
}

void *mupixfs_load_file(const char *name, size_t *size) {
    if (!header) return NULL;

    uint8_t *base = (uint8_t *)mupixfs_base;

    for (uint32_t i = 0; i < header->num_files; i++) {
        if (strcmp(entries[i].name, name) == 0) {
            // Security check: ensure the file data is within the image
            if (entries[i].offset + entries[i].size > header->image_size) {
                kprint("MUPIXFS: File boundary overflow", RED, 1);
                return NULL;
            }
            if (size) *size = entries[i].size;
            return (void *)(base + entries[i].offset);
        }
    }

    return NULL;
}
