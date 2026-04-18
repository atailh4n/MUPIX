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

    // MAGIC KONTROLÜ (Bu 0x58465331 çıkmalı demiştik)
    if (header->magic != MUPIXFS_MAGIC)
    {
        kprint("FATAL: MUPIXFS MAGIC MISMATCH!", RED, 1);
        kprint("Found instead: ", RED, 0);
        kprint_hex(header->magic, WHITE_COLOR);
        kprint("", BLACK, 1);
        return;
    }

    // GÜVENLİ POINTER HESABI
    // sizeof(struct mupixfs_header) = 12 bytes (4 magic + 4 num_files + 4 image_size)
    entries = (struct mupixfs_entry *)((uint8_t *)mmap_addr + sizeof(struct mupixfs_header));

    kprint("Entry Size: ", WHITE_COLOR, 0);
    kprint_hex(sizeof(struct mupixfs_entry), WHITE_COLOR);

    char *first_file_name = (char *)((uint8_t *)mmap_addr + sizeof(struct mupixfs_header));

    kprint("Manual Name Check: [", WHITE_COLOR, 0);
    kprint(first_file_name, WHITE_COLOR, 0); // Burası "init" yazmalı!
    kprint("]\n", WHITE_COLOR, 1);

    // KRİTİK DEBUG
    // Eğer burada devasa bir sayı görüyorsan, imaj yanlış oluşturulmuştur.
    kprint("File count: ", WHITE_COLOR, 0);
    kprint_hex(header->num_files, WHITE_COLOR);
}

void *mupixfs_load_file(const char *name, size_t *size)
{
    if (!header)
        return NULL;

    uint8_t *base = (uint8_t *)mupixfs_base;

    for (uint32_t i = 0; i < header->num_files; i++)
    {
        // Debug: İsimleri ve uzunlukları karşılaştıralım
        tty_puts("Checking: [");
        tty_puts(entries[i].name);
        tty_puts("] against [");
        tty_puts((char *)name);
        tty_puts("]\n");

        tty_puts("Entries Pointer Check: 0x");
        char buf[32];
        itoa((uint32_t)entries, buf);
        tty_puts(buf);
        tty_puts("\nFirst Name in Load: ");
        tty_puts(entries[0].name);
        tty_puts("\n");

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
