// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/stat.h>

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

int main(int argc, char *argv[])
{
    if (argc < 3)
    {
        fprintf(stderr, "Usage: %s <output_image> <file1> <file2> ...\n", argv[0]);
        return 1;
    }

    char *output_filename = argv[1];
    int num_files = argc - 2;

    FILE *out = fopen(output_filename, "wb");
    if (!out)
    {
        perror("Error opening output file");
        return 1;
    }

    struct mupixfs_header header;
    memcpy(header.magic, MUPIXFS_MAGIC, 4);
    header.num_files = num_files;
    header.image_size = 0; // Will update later
    fwrite(&header, sizeof(header), 1, out);

    struct mupixfs_entry *entries = calloc(num_files, sizeof(struct mupixfs_entry));

    // Placeholder for entries
    long entries_pos = ftell(out);
    fwrite(entries, sizeof(struct mupixfs_entry), num_files, out);

    uint32_t current_offset = ftell(out);

    for (int i = 0; i < num_files; i++)
    {
        char *input_filename = argv[i + 2];
        FILE *in = fopen(input_filename, "rb");
        if (!in)
        {
            perror("Error opening input file");
            return 1;
        }

        struct stat st;
        stat(input_filename, &st);

        // Strip path from filename
        char *base_name = strrchr(input_filename, '/');
        if (base_name)
            base_name++;
        else
            base_name = input_filename;

        memset(entries[i].name, 0, MUPIXFS_MAX_FILENAME);
        strncpy(entries[i].name, base_name, MUPIXFS_MAX_FILENAME - 1);
        entries[i].offset = current_offset;
        entries[i].size = st.st_size;

        char *buffer = malloc(st.st_size);
        if (fread(buffer, st.st_size, 1, in) != 1 && st.st_size > 0)
        {
            perror("Error reading input file");
            return 1;
        }
        fwrite(buffer, st.st_size, 1, out);
        free(buffer);

        current_offset += st.st_size;
        fclose(in);
    }

    header.image_size = current_offset;
    fseek(out, 0, SEEK_SET);
    fwrite(&header, sizeof(header), 1, out);

    fseek(out, entries_pos, SEEK_SET);
    fwrite(entries, sizeof(struct mupixfs_entry), num_files, out);

    fclose(out);
    free(entries);

    printf("Created MUPIXFS image %s with %d files\n", output_filename, num_files);

    return 0;
}
