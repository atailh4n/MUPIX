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

    entries = (struct mupixfs_entry *)(mupixfs_base + sizeof(struct mupixfs_header));
    kprint("MUPIXFS: Initialized", GREEN, 1);
}

void *mupixfs_load_file(const char *name, size_t *size) {
    if (!header) return NULL;

    for (uint32_t i = 0; i < header->num_files; i++) {
        if (strcmp(entries[i].name, name) == 0) {
            if (size) *size = entries[i].size;
            return mupixfs_base + entries[i].offset;
        }
    }

    return NULL;
}
