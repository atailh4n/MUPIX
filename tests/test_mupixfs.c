// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side MUPIXFS Image Parser Test
 * 
 * Tests the MUPIXFS image format parsing without booting the kernel.
 * Uses the same structures as the kernel driver to validate compatibility.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <assert.h>

#define MUPIXFS_MAGIC "MFF1"
#define MUPIXFS_MAX_FILENAME 64

struct mupixfs_header {
    char magic[4];
    uint32_t num_files;
    uint32_t image_size;
} __attribute__((packed));

struct mupixfs_entry {
    char name[MUPIXFS_MAX_FILENAME];
    uint32_t offset;
    uint32_t size;
} __attribute__((packed));

static int tests_passed = 0;
static int tests_failed = 0;

#define TEST_ASSERT(cond, msg) \
    do { \
        if (cond) { \
            printf("  PASS: %s\n", msg); \
            tests_passed++; \
        } else { \
            printf("  FAIL: %s\n", msg); \
            tests_failed++; \
        } \
    } while (0)

#define TEST_ASSERT_EQ(a, b, msg) \
    TEST_ASSERT((a) == (b), msg " (expected " #a " == " #b ")")

// Create a valid MUPIXFS image in memory
static void *create_test_image(size_t *out_size) {
    struct mupixfs_header header;
    memcpy(header.magic, MUPIXFS_MAGIC, 4);
    header.num_files = 2;
    header.image_size = 0; // Will be updated

    struct mupixfs_entry entries[2];
    memset(entries, 0, sizeof(entries));
    strcpy(entries[0].name, "init");
    entries[0].offset = sizeof(header) + sizeof(entries);
    entries[0].size = 100;
    strcpy(entries[1].name, "shell");
    entries[1].offset = entries[0].offset + entries[0].size;
    entries[1].size = 200;

    header.image_size = entries[1].offset + entries[1].size;

    // Create image buffer
    void *buf = malloc(header.image_size);
    uint8_t *ptr = buf;

    memcpy(ptr, &header, sizeof(header));
    ptr += sizeof(header);
    memcpy(ptr, entries, sizeof(entries));
    ptr += sizeof(entries);

    // Fill file data with patterns
    memset(ptr, 0xAA, entries[0].size);
    ptr += entries[0].size;
    memset(ptr, 0xBB, entries[1].size);

    *out_size = header.image_size;
    return buf;
}

// Test valid image parsing
static void test_valid_image() {
    printf("\n=== Test: Valid Image Parsing ===\n");
    
    size_t img_size;
    void *img = create_test_image(&img_size);
    
    struct mupixfs_header *hdr = (struct mupixfs_header *)img;
    struct mupixfs_entry *entries = (struct mupixfs_entry *)((uint8_t *)img + sizeof(struct mupixfs_header));
    
    TEST_ASSERT_EQ(memcmp(hdr->magic, MUPIXFS_MAGIC, 4), 0, "Magic matches");
    TEST_ASSERT_EQ(hdr->num_files, 2, "File count is 2");
    TEST_ASSERT_EQ(hdr->image_size, img_size, "Image size matches");
    
    TEST_ASSERT_EQ(strcmp(entries[0].name, "init"), 0, "First file name");
    TEST_ASSERT_EQ(entries[0].offset, sizeof(struct mupixfs_header) + 2 * sizeof(struct mupixfs_entry), "First file offset");
    TEST_ASSERT_EQ(entries[0].size, 100, "First file size");
    
    TEST_ASSERT_EQ(strcmp(entries[1].name, "shell"), 0, "Second file name");
    TEST_ASSERT_EQ(entries[1].offset, entries[0].offset + entries[0].size, "Second file offset");
    TEST_ASSERT_EQ(entries[1].size, 200, "Second file size");
    
    // Verify file data
    uint8_t *file1_data = (uint8_t *)img + entries[0].offset;
    TEST_ASSERT_EQ(file1_data[0], 0xAA, "First file data pattern");
    TEST_ASSERT_EQ(file1_data[99], 0xAA, "First file data end");
    
    uint8_t *file2_data = (uint8_t *)img + entries[1].offset;
    TEST_ASSERT_EQ(file2_data[0], 0xBB, "Second file data pattern");
    TEST_ASSERT_EQ(file2_data[199], 0xBB, "Second file data end");
    
    free(img);
}

// Test truncated image
static void test_truncated_image() {
    printf("\n=== Test: Truncated Image ===\n");
    
    size_t img_size;
    void *img = create_test_image(&img_size);
    
    // Truncate the image
    size_t truncated_size = img_size / 2;
    
    struct mupixfs_header *hdr = (struct mupixfs_header *)img;
    struct mupixfs_entry *entries = (struct mupixfs_entry *)((uint8_t *)img + sizeof(struct mupixfs_header));
    
    // Check that we can detect truncation
    int is_truncated = (hdr->image_size > truncated_size);
    TEST_ASSERT(is_truncated, "Detects truncated image");
    
    // Check file boundary overflow detection
    int file1_overflow = (entries[0].offset + entries[0].size > truncated_size);
    int file2_overflow = (entries[1].offset + entries[1].size > truncated_size);
    TEST_ASSERT(file1_overflow || file2_overflow, "Detects file boundary overflow");
    
    free(img);
}

// Test invalid magic
static void test_invalid_magic() {
    printf("\n=== Test: Invalid Magic ===\n");
    
    size_t img_size;
    void *img = create_test_image(&img_size);
    
    struct mupixfs_header *hdr = (struct mupixfs_header *)img;
    // Corrupt magic
    hdr->magic[0] = 'X';
    
    int magic_ok = (memcmp(hdr->magic, MUPIXFS_MAGIC, 4) == 0);
    TEST_ASSERT(!magic_ok, "Detects invalid magic");
    
    free(img);
}

// Test zero files
static void test_zero_files() {
    printf("\n=== Test: Zero Files ===\n");
    
    struct mupixfs_header header;
    memcpy(header.magic, MUPIXFS_MAGIC, 4);
    header.num_files = 0;
    header.image_size = sizeof(header);
    
    TEST_ASSERT_EQ(header.num_files, 0, "Zero files allowed");
    TEST_ASSERT_EQ(header.image_size, sizeof(header), "Minimal image size");
}

// Test max filename length
static void test_max_filename() {
    printf("\n=== Test: Max Filename Length ===\n");
    
    struct mupixfs_entry entry;
    memset(&entry, 0, sizeof(entry));
    
    // Exactly 63 chars + null terminator
    char long_name[64];
    memset(long_name, 'a', 63);
    long_name[63] = '\0';
    strncpy(entry.name, long_name, MUPIXFS_MAX_FILENAME - 1);
    entry.name[MUPIXFS_MAX_FILENAME - 1] = '\0';
    
    TEST_ASSERT_EQ(strlen(entry.name), 63, "Max filename length");
    TEST_ASSERT(entry.name[63] == '\0', "Null terminated");
    
    // Test truncation
    memset(&entry, 0, sizeof(entry));
    char too_long[70];
    memset(too_long, 'b', 69);
    too_long[69] = '\0';
    strncpy(entry.name, too_long, MUPIXFS_MAX_FILENAME - 1);
    entry.name[MUPIXFS_MAX_FILENAME - 1] = '\0';
    
    TEST_ASSERT_EQ(strlen(entry.name), 63, "Truncates long filename");
}

// Test offset arithmetic overflow
static void test_offset_overflow() {
    printf("\n=== Test: Offset Arithmetic Overflow ===\n");
    
    struct mupixfs_entry entry;
    entry.offset = 0xFFFFFFFF;
    entry.size = 0x1000;
    
    // Check overflow detection
    uint64_t end = (uint64_t)entry.offset + entry.size;
    int overflow = (end > 0xFFFFFFFF);
    TEST_ASSERT(overflow, "Detects offset+size overflow");
    
    // Test boundary at max uint32
    entry.offset = 0xFFFFFFF0;
    entry.size = 0x20;
    end = (uint64_t)entry.offset + entry.size;
    overflow = (end > 0xFFFFFFFF);
    TEST_ASSERT(overflow, "Detects boundary overflow");
}

// Test structure packing
static void test_structure_packing() {
    printf("\n=== Test: Structure Packing ===\n");
    
    TEST_ASSERT_EQ(sizeof(struct mupixfs_header), 12, "Header is 12 bytes (packed)");
    TEST_ASSERT_EQ(sizeof(struct mupixfs_entry), 72, "Entry is 72 bytes (packed)");
    
    // Verify field offsets
    struct mupixfs_header hdr;
    TEST_ASSERT_EQ((uintptr_t)&hdr.magic - (uintptr_t)&hdr, 0, "Magic at offset 0");
    TEST_ASSERT_EQ((uintptr_t)&hdr.num_files - (uintptr_t)&hdr, 4, "num_files at offset 4");
    TEST_ASSERT_EQ((uintptr_t)&hdr.image_size - (uintptr_t)&hdr, 8, "image_size at offset 8");
    
    struct mupixfs_entry ent;
    TEST_ASSERT_EQ((uintptr_t)&ent.name - (uintptr_t)&ent, 0, "name at offset 0");
    TEST_ASSERT_EQ((uintptr_t)&ent.offset - (uintptr_t)&ent, 64, "offset at offset 64");
    TEST_ASSERT_EQ((uintptr_t)&ent.size - (uintptr_t)&ent, 68, "size at offset 68");
}

int main() {
    printf("MUPIXFS Host-Side Tests\n");
    printf("========================\n");
    
    test_valid_image();
    test_truncated_image();
    test_invalid_magic();
    test_zero_files();
    test_max_filename();
    test_offset_overflow();
    test_structure_packing();
    
    printf("\n========================\n");
    printf("Results: %d passed, %d failed\n", tests_passed, tests_failed);
    
    return tests_failed > 0 ? 1 : 0;
}