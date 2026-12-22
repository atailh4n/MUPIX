// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side tests for the FAT32 core.
 *
 * These tests compile the REAL libs/libfat32/fat32.c (plus the real block
 * layer) and drive it with in-memory fake block devices.  FAT32 images are
 * built programmatically below (BPB, FSInfo, FATs, directories, files) so
 * the suite needs no external tools and is fully reproducible.
 */

#include <libfat32/fat32.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Test harness                                                        */
/* ------------------------------------------------------------------ */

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

#define TEST_ASSERT_EQ(actual, expected, msg) \
    do { \
        long long a_ = (long long)(actual); \
        long long e_ = (long long)(expected); \
        if (a_ == e_) { \
            printf("  PASS: %s\n", msg); \
            tests_passed++; \
        } else { \
            printf("  FAIL: %s (got %lld, expected %lld)\n", msg, a_, e_); \
            tests_failed++; \
        } \
    } while (0)

/* ------------------------------------------------------------------ */
/* Little-endian writers                                              */
/* ------------------------------------------------------------------ */

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ------------------------------------------------------------------ */
/* FAT32 image builder                                                */
/* ------------------------------------------------------------------ */

#define IMG_BPS       512
#define IMG_SPC       1
#define IMG_RESERVED  32
#define IMG_NFATS     2
#define IMG_MEDIA     0xF8
#define IMG_MIN_CLUSTERS 65525

#define FAT_EOC       0x0FFFFFFFu
#define FAT_BAD       0x0FFFFFF7u

typedef struct fat_image {
    uint8_t *data;
    size_t bytes;
    uint32_t bps;
    uint32_t spc;
    uint32_t reserved;
    uint32_t num_fats;
    uint32_t fat_size;
    uint32_t total_sectors;
    uint32_t cluster_count;
    uint32_t cluster_bytes;
    uint32_t root_cluster;
    uint32_t next_cluster;
} fat_image_t;

static uint32_t div_up(uint32_t a, uint32_t b)
{
    return (a + b - 1) / b;
}

static uint64_t image_fat_offset(const fat_image_t *img, uint32_t fat,
                                 uint32_t cluster)
{
    return ((uint64_t)img->reserved + (uint64_t)fat * img->fat_size) * img->bps +
           (uint64_t)cluster * 4;
}

static void image_fat_set(fat_image_t *img, uint32_t fat, uint32_t cluster,
                          uint32_t value)
{
    put32(img->data + image_fat_offset(img, fat, cluster),
          value & 0x0FFFFFFF);
}

static uint32_t image_fat_get(const fat_image_t *img, uint32_t fat,
                              uint32_t cluster)
{
    return get32(img->data + image_fat_offset(img, fat, cluster)) & 0x0FFFFFFF;
}

static void image_fat_set_all(fat_image_t *img, uint32_t cluster,
                              uint32_t value)
{
    for (uint32_t f = 0; f < img->num_fats; f++)
        image_fat_set(img, f, cluster, value);
}

static uint8_t *image_cluster_ptr(const fat_image_t *img, uint32_t cluster)
{
    const uint64_t data_sector =
        (uint64_t)img->reserved + (uint64_t)img->num_fats * img->fat_size;

    return img->data + (data_sector + (uint64_t)(cluster - 2) * img->spc) *
                           img->bps;
}

static void image_fsinfo(uint8_t *sector)
{
    put32(sector, 0x41615252);
    put32(sector + 484, 0x61417272);
    put32(sector + 488, 0xFFFFFFFF);
    put32(sector + 492, 0xFFFFFFFF);
    put32(sector + 508, 0xAA550000);
}

static void image_create(fat_image_t *img, uint32_t bps, uint32_t spc,
                         uint32_t clusters, uint32_t num_fats,
                         uint32_t reserved, const char *label,
                         uint8_t ext_flags)
{
    uint8_t *b;

    memset(img, 0, sizeof(*img));
    img->bps = bps;
    img->spc = spc;
    img->reserved = reserved;
    img->num_fats = num_fats;
    img->cluster_count = clusters;
    img->cluster_bytes = bps * spc;
    img->fat_size = div_up((clusters + 2) * 4, bps);
    img->total_sectors = reserved + num_fats * img->fat_size + clusters * spc;
    img->root_cluster = 2;
    img->next_cluster = 3;
    img->bytes = (size_t)img->total_sectors * bps;
    img->data = calloc(1, img->bytes);
    if (!img->data) {
        fprintf(stderr, "out of memory building a %zu byte image\n",
                img->bytes);
        exit(2);
    }

    b = img->data;
    b[0] = 0xEB;
    b[1] = 0x3C;
    b[2] = 0x90;
    memcpy(b + 3, "MUPIXTST", 8);
    put16(b + 11, (uint16_t)bps);
    b[13] = (uint8_t)spc;
    put16(b + 14, (uint16_t)reserved);
    b[16] = (uint8_t)num_fats;
    put16(b + 17, 0);                 /* root entries: 0 on FAT32 */
    put16(b + 19, 0);                 /* total sectors 16: use the 32-bit field */
    b[21] = IMG_MEDIA;
    put16(b + 24, 0);                 /* sectors per FAT (FAT16 field) */
    put32(b + 28, 0);                 /* hidden sectors */
    put32(b + 32, img->total_sectors);
    put32(b + 36, img->fat_size);
    put32(b + 40, ext_flags);
    put16(b + 42, 0);                 /* FAT32 version */
    put32(b + 44, img->root_cluster);
    put16(b + 48, 1);                 /* FSInfo sector */
    put16(b + 50, 6);                 /* backup boot sector */
    b[64] = 0x80;
    b[66] = 0x29;
    put32(b + 67, 0x12345678);
    memset(b + 71, ' ', 11);
    memcpy(b + 71, "MUPIXTEST  ", 11);
    memset(b + 82, ' ', 8);
    memcpy(b + 82, label, strlen(label) > 8 ? 8 : strlen(label));
    put16(b + 510, 0xAA55);

    image_fsinfo(img->data + bps);

    for (uint32_t f = 0; f < num_fats; f++) {
        image_fat_set(img, f, 0, 0x0FFFFFF8); /* media + EOC bits */
        image_fat_set(img, f, 1, FAT_EOC);    /* clean shutdown */
    }
    image_fat_set_all(img, 2, FAT_EOC);       /* root directory */
}

static void image_destroy(fat_image_t *img)
{
    free(img->data);
    img->data = NULL;
    img->bytes = 0;
}

static uint32_t image_alloc_cluster(fat_image_t *img)
{
    uint32_t cluster = img->next_cluster++;

    if (cluster >= img->cluster_count + 2) {
        fprintf(stderr, "image builder ran out of clusters\n");
        exit(2);
    }
    image_fat_set_all(img, cluster, FAT_EOC);
    memset(image_cluster_ptr(img, cluster), 0, img->cluster_bytes);
    return cluster;
}

/* Find a free 32-byte slot in a directory, extending its chain if needed. */
static uint8_t *image_dir_slot(fat_image_t *img, uint32_t dir)
{
    uint32_t cluster = dir;
    uint32_t steps = 0;

    for (;;) {
        uint8_t *base = image_cluster_ptr(img, cluster);

        for (uint32_t off = 0; off < img->cluster_bytes; off += 32) {
            if (base[off] == 0x00 || base[off] == 0xE5)
                return base + off;
        }

        {
            uint32_t next = image_fat_get(img, 0, cluster);

            if (next >= 0x0FFFFFF8) {
                uint32_t fresh = image_alloc_cluster(img);

                image_fat_set_all(img, cluster, fresh);
                return image_cluster_ptr(img, fresh);
            }
            cluster = next;
        }
        if (++steps >= img->cluster_count) {
            fprintf(stderr, "directory chain loop while building image\n");
            exit(2);
        }
    }
}

static uint8_t image_checksum(const uint8_t name[11])
{
    uint8_t sum = 0;

    for (int i = 0; i < 11; i++)
        sum = (uint8_t)(((sum & 1) ? 0x80 : 0) + (sum >> 1) + name[i]);
    return sum;
}

static void make_short11(const char *name, uint8_t out[11])
{
    const char *dot = strrchr(name, '.');
    size_t base_len = dot ? (size_t)(dot - name) : strlen(name);
    size_t ext_len = dot ? strlen(dot + 1) : 0;

    memset(out, ' ', 11);
    if (base_len > 8)
        base_len = 8;
    if (ext_len > 3)
        ext_len = 3;

    for (size_t i = 0; i < base_len; i++) {
        char c = name[i];
        out[i] = (c >= 'a' && c <= 'z') ? (uint8_t)(c - 'a' + 'A') : (uint8_t)c;
    }
    for (size_t i = 0; i < ext_len; i++) {
        char c = dot[1 + i];
        out[8 + i] = (c >= 'a' && c <= 'z') ? (uint8_t)(c - 'a' + 'A')
                                           : (uint8_t)c;
    }
}

static void image_add_short(fat_image_t *img, uint32_t dir,
                            const uint8_t name11[11], uint8_t attr,
                            uint32_t first_cluster, uint32_t size,
                            uint8_t nt_flags)
{
    uint8_t *slot = image_dir_slot(img, dir);

    memset(slot, 0, 32);
    memcpy(slot, name11, 11);
    slot[11] = attr;
    slot[12] = nt_flags;
    put16(slot + 20, (uint16_t)(first_cluster >> 16));
    put16(slot + 26, (uint16_t)first_cluster);
    put32(slot + 28, size);
}

/* Write one LFN entry.  @ord is the 1-based ordinal, @last sets 0x40. */
static void image_lfn_entry(fat_image_t *img, uint32_t dir, uint8_t ord,
                            bool last, uint8_t checksum, const char *name,
                            size_t name_len)
{
    static const uint8_t offsets[13] = {
        1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30
    };
    uint8_t *slot = image_dir_slot(img, dir);
    size_t base = (size_t)(ord - 1) * 13;

    memset(slot, 0, 32);
    slot[0] = (uint8_t)(ord | (last ? 0x40 : 0));
    slot[11] = 0x0F;
    slot[13] = checksum;

    for (int i = 0; i < 13; i++) {
        size_t index = base + (size_t)i;
        uint16_t unit;

        if (index < name_len)
            unit = (uint8_t)name[index];
        else if (index == name_len)
            unit = 0x0000;
        else
            unit = 0xFFFF;
        put16(slot + offsets[i], unit);
    }
}

static void image_add_lfn(fat_image_t *img, uint32_t dir, const char *name,
                          const uint8_t name11[11])
{
    const size_t len = strlen(name);
    const uint8_t checksum = image_checksum(name11);
    const size_t entries = (len + 1 + 12) / 13;

    for (size_t ord = entries; ord >= 1; ord--)
        image_lfn_entry(img, dir, (uint8_t)ord, ord == entries, checksum,
                        name, len);
}

/* Add a file (optionally with a long name) and return its first cluster. */
static uint32_t image_add_file(fat_image_t *img, uint32_t dir,
                               const char *long_name, const char *short_name,
                               const void *content, size_t size)
{
    uint8_t name11[11];
    const size_t total = size;
    uint32_t first = 0;
    uint32_t prev = 0;
    uint32_t clusters = size ? div_up((uint32_t)size, img->cluster_bytes) : 0;
    const uint8_t *src = content;

    for (uint32_t i = 0; i < clusters; i++) {
        uint32_t c = image_alloc_cluster(img);

        if (i == 0)
            first = c;
        else
            image_fat_set_all(img, prev, c);
        prev = c;
    }

    for (uint32_t i = 0; i < clusters; i++) {
        uint8_t *dst = image_cluster_ptr(img, first + i);
        size_t chunk = size < img->cluster_bytes ? size : img->cluster_bytes;

        memcpy(dst, src, chunk);
        src += chunk;
        size -= chunk;
    }

    make_short11(short_name, name11);
    if (long_name)
        image_add_lfn(img, dir, long_name, name11);
    image_add_short(img, dir, name11, 0x20, first, (uint32_t)total, 0);
    return first;
}

/* Add a file with an explicit size (useful for corrupt-chain tests). */
static uint32_t image_add_file_sized(fat_image_t *img, uint32_t dir,
                                     const char *short_name, uint32_t size)
{
    uint8_t name11[11];
    uint32_t first = 0;
    uint32_t prev = 0;
    uint32_t clusters = div_up(size, img->cluster_bytes);

    for (uint32_t i = 0; i < clusters; i++) {
        uint32_t c = image_alloc_cluster(img);

        if (i == 0)
            first = c;
        else
            image_fat_set_all(img, prev, c);
        prev = c;
    }

    make_short11(short_name, name11);
    image_add_short(img, dir, name11, 0x20, first, size, 0);
    return first;
}

static uint32_t image_add_dir(fat_image_t *img, uint32_t parent,
                              const char *long_name, const char *short_name)
{
    uint8_t name11[11];
    uint8_t dot[11];
    uint8_t dotdot[11];
    uint32_t cluster = image_alloc_cluster(img);

    memset(dot, ' ', sizeof(dot));
    dot[0] = '.';
    image_add_short(img, cluster, dot, 0x10, cluster, 0, 0);

    memset(dotdot, ' ', sizeof(dotdot));
    dotdot[0] = '.';
    dotdot[1] = '.';
    image_add_short(img, cluster, dotdot, 0x10,
                    parent == img->root_cluster ? 0 : parent, 0, 0);

    make_short11(short_name, name11);
    if (long_name)
        image_add_lfn(img, parent, long_name, name11);
    image_add_short(img, parent, name11, 0x10, cluster, 0, 0);
    return cluster;
}

/* ------------------------------------------------------------------ */
/* Fake block device                                                   */
/* ------------------------------------------------------------------ */

typedef struct fake_dev {
    block_device_t block;
    fat_image_t *image;
    int writes;
    bool fail_next_read;
    /* FAT[1] snapshots taken while the driver writes, for the dirty test. */
    uint32_t fat1_seen[64];
    int fat1_count;
    bool saw_dirty;
} fake_dev_t;

static int fake_read(block_device_t *dev, uint64_t lba, uint32_t count,
                     void *buf)
{
    fake_dev_t *fake = dev->driver_data;
    const fat_image_t *img = fake->image;
    const uint64_t off = lba * dev->sector_size;
    const size_t want = (size_t)count * dev->sector_size;
    size_t avail;

    if (fake->fail_next_read) {
        fake->fail_next_read = false;
        return -1;
    }
    if (off > img->bytes)
        return -1;

    avail = (size_t)(img->bytes - off);
    if (avail >= want) {
        memcpy(buf, img->data + off, want);
    } else {
        memcpy(buf, img->data + off, avail);
        memset((uint8_t *)buf + avail, 0, want - avail);
    }
    return 0;
}

static int fake_write(block_device_t *dev, uint64_t lba, uint32_t count,
                      const void *buf)
{
    fake_dev_t *fake = dev->driver_data;
    fat_image_t *img = fake->image;
    const uint64_t off = lba * dev->sector_size;
    const size_t want = (size_t)count * dev->sector_size;
    const uint64_t fat1_off = (uint64_t)img->reserved * img->bps + 4;
    const uint8_t *src = buf;

    if (off > img->bytes || want > img->bytes - off)
        return -1;

    /* Snapshot FAT[1] whenever a write covers it (whole device sector). */
    if (off <= fat1_off && off + want >= fat1_off + 4) {
        const size_t at = (size_t)(fat1_off - off);
        const uint32_t value = (uint32_t)src[at] |
                               ((uint32_t)src[at + 1] << 8) |
                               ((uint32_t)src[at + 2] << 16) |
                               ((uint32_t)src[at + 3] << 24);

        if (fake->fat1_count < (int)(sizeof(fake->fat1_seen) /
                                    sizeof(fake->fat1_seen[0])))
            fake->fat1_seen[fake->fat1_count++] = value;
        if ((value & 0x08000000u) == 0)
            fake->saw_dirty = true;
    }

    memcpy(img->data + off, buf, want);
    fake->writes++;
    return 0;
}

static void fake_init(fake_dev_t *fake, fat_image_t *img,
                      uint32_t sector_size)
{
    memset(fake, 0, sizeof(*fake));
    fake->block.name = "hda";
    fake->block.sector_size = sector_size;
    fake->block.sector_count = (img->bytes + sector_size - 1) / sector_size;
    fake->block.read = fake_read;
    fake->block.write = fake_write;
    fake->block.driver_data = fake;
    fake->image = img;
}

/* ------------------------------------------------------------------ */
/* Tests                                                               */
/* ------------------------------------------------------------------ */

static bool has_name(const fat32_dir_entry_t *entries, size_t count,
                     const char *name)
{
    for (size_t i = 0; i < count; i++)
        if (strcmp(entries[i].name, name) == 0)
            return true;
    return false;
}

/* 1. Mount, lookup, readdir, open/read (multi-cluster + partial). */
static void test_basic(void)
{
    fat_image_t img;
    fake_dev_t dev;
    fat32_volume_t vol;
    fat32_dir_entry_t entry;
    fat32_dir_entry_t entries[16];
    fat32_file_t file;
    size_t count = 0;
    const char hello[] = "Hello, FAT32!\n";
    const size_t big_size = 3 * IMG_BPS + 100;
    uint8_t *big = malloc(big_size);
    uint8_t *out = malloc(big_size);
    uint32_t sub;
    uint32_t a;
    uint32_t b;

    printf("\n=== Test: mount, lookup, readdir, read ===\n");

    for (size_t i = 0; i < big_size; i++)
        big[i] = (uint8_t)(i * 37 + 11);

    image_create(&img, IMG_BPS, IMG_SPC, IMG_MIN_CLUSTERS, IMG_NFATS,
                 IMG_RESERVED, "FAT32", 0);
    image_add_file(&img, img.root_cluster, NULL, "HELLO.TXT", hello,
                   sizeof(hello) - 1);
    image_add_file(&img, img.root_cluster, "A long file name.txt",
                   "LONGFI~1.TXT", "long", 4);
    sub = image_add_dir(&img, img.root_cluster, "SUBDIR", "SUBDIR");
    image_add_file(&img, sub, NULL, "NESTED.DAT", "nested", 6);
    a = image_add_dir(&img, img.root_cluster, "A", "A");
    b = image_add_dir(&img, a, "B", "B");
    image_add_file(&img, b, "deep.txt", "DEEP.TXT", "deep", 4);
    image_add_file(&img, img.root_cluster, "BIG.BIN", "BIG.BIN", big,
                   big_size);

    fake_init(&dev, &img, 512);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK, "mount valid image");
    TEST_ASSERT_EQ(vol.cluster_count, IMG_MIN_CLUSTERS, "cluster count parsed");
    TEST_ASSERT_EQ(vol.cluster_bytes, IMG_BPS * IMG_SPC, "cluster bytes parsed");
    TEST_ASSERT_EQ(vol.active_fat, 0, "active FAT defaults to 0");
    TEST_ASSERT(!vol.dirty, "clean volume");

    TEST_ASSERT_EQ(fat32_lookup(&vol, "/HELLO.TXT", &entry), FAT32_OK,
                   "lookup 8.3 file");
    /* Put the root in slot 1, then leave a hole in slot 0 by failing
     * a miss. Looking up the root again must hit the later slot. */
    fat32_cache_invalidate(&vol);
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/HELLO.TXT", &entry), FAT32_OK,
                   "prime root sector");
    vol.cache[1] = vol.cache[0];
    vol.cache[0].valid = false;
    dev.fail_next_read = true;
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/SUBDIR/NESTED.DAT", &entry), FAT32_ERR_IO,
                   "failed subdirectory read leaves a hole before the root");
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/HELLO.TXT", &entry), FAT32_OK,
                   "root remains readable after failed miss");
    TEST_ASSERT(!vol.cache[0].valid && vol.cache[1].valid,
                "cached sector is never duplicated into an earlier hole");
    TEST_ASSERT_EQ(entry.size, sizeof(hello) - 1, "8.3 file size");
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/A long file name.txt", &entry),
                   FAT32_OK, "lookup long name");
    TEST_ASSERT(strcmp(entry.name, "A long file name.txt") == 0,
                "long name preserved");
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/a LONG file NAME.txt", &entry),
                   FAT32_OK, "long name lookup is case-insensitive");
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/subdir/nested.dat", &entry), FAT32_OK,
                   "nested lookup");
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/A/B/deep.txt", &entry), FAT32_OK,
                   "deep nested lookup");
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/NOPE", &entry), FAT32_ERR_NOT_FOUND,
                   "missing entry");
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/HELLO.TXT/x", &entry),
                   FAT32_ERR_NOT_DIR, "file cannot continue a path");

    TEST_ASSERT_EQ(fat32_readdir(&vol, "/", entries, 16, &count), FAT32_OK,
                   "readdir root");
    TEST_ASSERT_EQ(count, 5, "readdir root count");
    TEST_ASSERT(has_name(entries, count, "HELLO.TXT"), "readdir sees 8.3 file");
    TEST_ASSERT(has_name(entries, count, "A long file name.txt"),
                "readdir prefers the long name");
    TEST_ASSERT(has_name(entries, count, "SUBDIR"), "readdir sees directory");
    TEST_ASSERT(has_name(entries, count, "BIG.BIN"), "readdir sees big file");

    TEST_ASSERT_EQ(fat32_open(&vol, "/BIG.BIN", &file), FAT32_OK,
                   "open multi-cluster file");
    {
        size_t total = 0;
        int rc = FAT32_OK;

        while (total < big_size && rc == FAT32_OK) {
            size_t got = 0;

            rc = fat32_read(&file, out + total, 100, &got);
            total += got;
            if (got == 0)
                break;
        }
        TEST_ASSERT_EQ(rc, FAT32_OK, "read multi-cluster file");
        TEST_ASSERT_EQ(total, big_size, "read every byte");
        TEST_ASSERT(memcmp(out, big, big_size) == 0, "multi-cluster content");
    }

    TEST_ASSERT_EQ(fat32_open(&vol, "/BIG.BIN", &file), FAT32_OK,
                   "reopen multi-cluster file");
    {
        size_t n1 = 0;
        size_t n2 = 0;

        TEST_ASSERT_EQ(fat32_read(&file, out, 10, &n1), FAT32_OK,
                       "partial read 1");
        TEST_ASSERT_EQ(n1, 10, "partial read 1 length");
        TEST_ASSERT_EQ(fat32_read(&file, out + 10, big_size - 10, &n2),
                       FAT32_OK, "partial read 2");
        TEST_ASSERT_EQ(n2, big_size - 10, "partial read 2 length");
        TEST_ASSERT(memcmp(out, big, big_size) == 0,
                    "partial reads concatenate exactly");
    }

    TEST_ASSERT_EQ(fat32_open(&vol, "/SUBDIR", &file), FAT32_ERR_IS_DIR,
                   "open directory as file rejected");
    TEST_ASSERT_EQ(fat32_readdir(&vol, "/HELLO.TXT", entries, 16, &count),
                   FAT32_ERR_NOT_DIR, "readdir on a file rejected");

    free(big);
    free(out);
    image_destroy(&img);
}

/* 2. FAT type is decided by cluster count only, never by the label. */
static void test_type_detection(void)
{
    fat_image_t img;
    fake_dev_t dev;
    fat32_volume_t vol;

    printf("\n=== Test: type detection by cluster count ===\n");

    image_create(&img, IMG_BPS, IMG_SPC, IMG_MIN_CLUSTERS - 1, IMG_NFATS,
                 IMG_RESERVED, "FAT32", 0);
    fake_init(&dev, &img, 512);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_ERR_NOT_FAT32,
                   "65524 clusters labelled FAT32 is rejected");
    image_destroy(&img);

    image_create(&img, IMG_BPS, IMG_SPC, IMG_MIN_CLUSTERS, IMG_NFATS,
                 IMG_RESERVED, "FAT16", 0);
    fake_init(&dev, &img, 512);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK,
                   "FAT32 cluster count labelled FAT16 still mounts");
    image_destroy(&img);
}

/* 3. Dirty/hard-error bits and the FAT[0] media check. */
static void test_dirty_and_fat0(void)
{
    fat_image_t img;
    fake_dev_t dev;
    fat32_volume_t vol;

    printf("\n=== Test: dirty flag, hard error and FAT[0] ===\n");

    image_create(&img, IMG_BPS, IMG_SPC, IMG_MIN_CLUSTERS, IMG_NFATS,
                 IMG_RESERVED, "FAT32", 0);
    fake_init(&dev, &img, 512);

    image_fat_set_all(&img, 1, 0x0FFFFFFF & ~0x08000000u & ~0x04000000u);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK,
                   "dirty volume still mounts read-only");
    TEST_ASSERT(vol.dirty, "clean-shutdown bit clear -> dirty");
    TEST_ASSERT(!vol.hard_error, "hard-error bit clear");

    image_fat_set_all(&img, 1, 0x0FFFFFFF);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK,
                   "hard-error volume still mounts");
    TEST_ASSERT(!vol.dirty, "clean bit set -> clean");
    TEST_ASSERT(vol.hard_error, "hard-error bit recorded");

    image_fat_set_all(&img, 1, 0x0FFFFFFF);
    image_fat_set_all(&img, 0, 0x12345678);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_ERR_NOT_FAT32,
                   "FAT[0] without EOC bits is rejected");

    image_fat_set_all(&img, 0, 0x0FFFFFF8);
    img.data[21] = 0xF0; /* BPB media differs from FAT[0]'s low byte */
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK,
                   "media mismatch is only a warning");
    TEST_ASSERT(vol.media_mismatch, "media mismatch recorded");

    image_destroy(&img);
}

/* 4. FSInfo is hints only: garbage never fails a mount. */
static void test_fsinfo(void)
{
    fat_image_t img;
    fake_dev_t dev;
    fat32_volume_t vol;
    uint8_t *fs;

    printf("\n=== Test: FSInfo hints ===\n");

    image_create(&img, IMG_BPS, IMG_SPC, IMG_MIN_CLUSTERS, IMG_NFATS,
                 IMG_RESERVED, "FAT32", 0);
    fake_init(&dev, &img, 512);
    fs = img.data + img.bps;

    put32(fs, 0xDEADBEEF);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK,
                   "bad FSInfo signature does not fail mount");
    TEST_ASSERT(!vol.fsinfo_free_valid && !vol.fsinfo_next_valid,
                "bad signature yields no hints");

    image_fsinfo(fs);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK,
                   "0xFFFFFFFF hints do not fail mount");
    TEST_ASSERT(!vol.fsinfo_free_valid && !vol.fsinfo_next_valid,
                "0xFFFFFFFF means unknown");

    image_fsinfo(fs);
    put32(fs + 488, img.cluster_count + 1); /* impossible free count */
    put32(fs + 492, img.cluster_count + 2); /* next free out of range */
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK,
                   "impossible hints do not fail mount");
    TEST_ASSERT(!vol.fsinfo_free_valid, "impossible free count ignored");
    TEST_ASSERT(!vol.fsinfo_next_valid, "out-of-range next free ignored");

    image_fsinfo(fs);
    put32(fs + 488, 100);
    put32(fs + 492, 10);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK,
                   "valid FSInfo mounts");
    TEST_ASSERT(vol.fsinfo_free_valid && vol.fsinfo_free == 100,
                "valid free count exposed as a hint");
    TEST_ASSERT(vol.fsinfo_next_valid && vol.fsinfo_next == 10,
                "valid next free exposed as a hint");

    image_destroy(&img);
}

/* 5. LFN validation: checksum, ordering, partials and length limits. */
static void test_lfn(void)
{
    fat_image_t img;
    fake_dev_t dev;
    fat32_volume_t vol;
    fat32_dir_entry_t entry;
    uint8_t name11[11];
    char name255[256];
    char name256[257];
    const char *valid = "Valid Long Name.txt";

    printf("\n=== Test: long file names ===\n");

    image_create(&img, IMG_BPS, IMG_SPC, IMG_MIN_CLUSTERS, IMG_NFATS,
                 IMG_RESERVED, "FAT32", 0);
    fake_init(&dev, &img, 512);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK, "mount LFN image");

    image_add_file(&img, img.root_cluster, valid, "VALIDL~1.TXT", "x", 1);
    fat32_cache_invalidate(&vol);
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/Valid Long Name.txt", &entry),
                   FAT32_OK, "valid reverse LFN sequence accepted");

    /* Wrong checksum: the short name must be used instead. */
    make_short11("BADSUM.TXT", name11);
    {
        const size_t len = strlen("Bad checksum name.txt");
        const size_t entries = (len + 1 + 12) / 13;

        for (size_t ord = entries; ord >= 1; ord--)
            image_lfn_entry(&img, img.root_cluster, (uint8_t)ord,
                            ord == entries,
                            (uint8_t)(image_checksum(name11) ^ 0xFF),
                            "Bad checksum name.txt", len);
    }
    image_add_short(&img, img.root_cluster, name11, 0x20, 0, 0, 0);
    fat32_cache_invalidate(&vol);
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/Bad checksum name.txt", &entry),
                   FAT32_ERR_NOT_FOUND, "wrong LFN checksum is discarded");
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/BADSUM.TXT", &entry), FAT32_OK,
                   "short name still usable after bad LFN");

    /* Out-of-order sequence (ascending instead of descending). */
    make_short11("ORDER.TXT", name11);
    {
        const size_t len = strlen("Out of order.txt");
        const size_t entries = (len + 1 + 12) / 13;
        const uint8_t checksum = image_checksum(name11);

        for (size_t ord = 1; ord <= entries; ord++)
            image_lfn_entry(&img, img.root_cluster, (uint8_t)ord,
                            ord == entries, checksum, "Out of order.txt", len);
    }
    image_add_short(&img, img.root_cluster, name11, 0x20, 0, 0, 0);
    fat32_cache_invalidate(&vol);
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/Out of order.txt", &entry),
                   FAT32_ERR_NOT_FOUND, "out-of-order LFN discarded");
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/ORDER.TXT", &entry), FAT32_OK,
                   "short name usable after out-of-order LFN");

    /* Partial sequence: the lowest ordinal is missing. */
    make_short11("PART.TXT", name11);
    {
        const size_t len = strlen("Partial name.txt");
        const size_t entries = (len + 1 + 12) / 13;
        const uint8_t checksum = image_checksum(name11);

        for (size_t ord = entries; ord >= 2; ord--)
            image_lfn_entry(&img, img.root_cluster, (uint8_t)ord,
                            ord == entries, checksum, "Partial name.txt", len);
    }
    image_add_short(&img, img.root_cluster, name11, 0x20, 0, 0, 0);
    fat32_cache_invalidate(&vol);
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/Partial name.txt", &entry),
                   FAT32_ERR_NOT_FOUND, "partial LFN discarded");
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/PART.TXT", &entry), FAT32_OK,
                   "short name usable after partial LFN");

    /* Exactly 255 characters is the limit; 256 must fall back to 8.3. */
    memset(name255, 'a', 255);
    name255[255] = '\0';
    memset(name256, 'b', 256);
    name256[256] = '\0';
    image_add_file(&img, img.root_cluster, name255, "LONG255.TXT", "y", 1);
    image_add_file(&img, img.root_cluster, name256, "LONG256.TXT", "z", 1);
    fat32_cache_invalidate(&vol);

    TEST_ASSERT_EQ(fat32_lookup(&vol, name255, &entry), FAT32_OK,
                   "255-character long name accepted");
    TEST_ASSERT_EQ(fat32_lookup(&vol, name256, &entry), FAT32_ERR_NAME,
                   "256-character path component rejected");
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/LONG256.TXT", &entry), FAT32_OK,
                   "8.3 fallback for the over-long name");
    {
        fat32_dir_entry_t list[16];
        size_t count = 0;
        bool leaked = false;

        TEST_ASSERT_EQ(fat32_readdir(&vol, "/", list, 16, &count), FAT32_OK,
                       "readdir after over-long LFN");
        for (size_t i = 0; i < count; i++)
            if (strcmp(list[i].name, name256) == 0)
                leaked = true;
        TEST_ASSERT(!leaked, "over-long LFN is not exposed");
    }

    image_destroy(&img);
}

/* 6. Device sector size and BPB sector size are independent. */
static void test_sector_size_independence(void)
{
    fat_image_t img;
    fake_dev_t dev;
    fat32_volume_t vol;
    fat32_file_t file;
    const char payload[] = "4Kn and 512e both work";
    uint8_t out[sizeof(payload)];

    printf("\n=== Test: 4Kn / BPB sector independence ===\n");

    /* Device 4096, BPB 512. */
    image_create(&img, 512, 1, IMG_MIN_CLUSTERS, 2, IMG_RESERVED, "FAT32", 0);
    image_add_file(&img, img.root_cluster, NULL, "DATA.BIN", payload,
                   sizeof(payload));
    fake_init(&dev, &img, 4096);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK,
                   "device 4096 / BPB 512 mounts");
    TEST_ASSERT_EQ(fat32_open(&vol, "/DATA.BIN", &file), FAT32_OK,
                   "open on 4Kn device");
    {
        size_t got = 0;

        TEST_ASSERT_EQ(fat32_read(&file, out, sizeof(out), &got), FAT32_OK,
                       "read on 4Kn device");
        TEST_ASSERT_EQ(got, sizeof(payload), "read length on 4Kn device");
        TEST_ASSERT(memcmp(out, payload, sizeof(payload)) == 0,
                    "content on 4Kn device");
    }
    image_destroy(&img);

    /* Device 512, BPB 4096. */
    image_create(&img, 4096, 1, IMG_MIN_CLUSTERS, 2, IMG_RESERVED, "FAT32", 0);
    image_add_file(&img, img.root_cluster, NULL, "DATA.BIN", payload,
                   sizeof(payload));
    fake_init(&dev, &img, 512);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK,
                   "device 512 / BPB 4096 mounts");
    TEST_ASSERT_EQ(fat32_open(&vol, "/DATA.BIN", &file), FAT32_OK,
                   "open with BPB 4096");
    {
        size_t got = 0;

        TEST_ASSERT_EQ(fat32_read(&file, out, sizeof(out), &got), FAT32_OK,
                       "read with BPB 4096");
        TEST_ASSERT_EQ(got, sizeof(payload), "read length with BPB 4096");
        TEST_ASSERT(memcmp(out, payload, sizeof(payload)) == 0,
                    "content with BPB 4096");
    }
    image_destroy(&img);
}

/* 7. Corrupt chains terminate with an error, never hang. */
static void test_corrupt_chains(void)
{
    fat_image_t img;
    fake_dev_t dev;
    fat32_volume_t vol;
    fat32_file_t file;
    uint8_t out[1024];
    uint32_t first;
    size_t got = 0;

    printf("\n=== Test: corrupt chains ===\n");

    image_create(&img, IMG_BPS, IMG_SPC, IMG_MIN_CLUSTERS, IMG_NFATS,
                 IMG_RESERVED, "FAT32", 0);
    first = image_add_file_sized(&img, img.root_cluster, "LOOP.BIN", 1024);
    fake_init(&dev, &img, 512);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK, "mount corrupt image");

    image_fat_set_all(&img, first, first); /* self-loop */
    fat32_cache_invalidate(&vol);
    TEST_ASSERT_EQ(fat32_open(&vol, "/LOOP.BIN", &file), FAT32_OK,
                   "open self-loop file");
    TEST_ASSERT(fat32_read(&file, out, sizeof(out), &got) < 0,
                "self-loop chain returns an error");
    TEST_ASSERT(got <= 512, "self-loop read stayed bounded");

    image_fat_set_all(&img, first, FAT_EOC); /* chain shorter than size */
    fat32_cache_invalidate(&vol);
    TEST_ASSERT_EQ(fat32_open(&vol, "/LOOP.BIN", &file), FAT32_OK,
                   "open short-chain file");
    TEST_ASSERT_EQ(fat32_read(&file, out, sizeof(out), &got),
                   FAT32_ERR_CORRUPT, "short chain is corruption");
    TEST_ASSERT_EQ(got, 0, "short chain read no complete buffer");

    image_fat_set_all(&img, first, img.cluster_count + 5); /* out of range */
    fat32_cache_invalidate(&vol);
    TEST_ASSERT_EQ(fat32_open(&vol, "/LOOP.BIN", &file), FAT32_OK,
                   "open out-of-range file");
    TEST_ASSERT_EQ(fat32_read(&file, out, sizeof(out), &got),
                   FAT32_ERR_CLUSTER, "out-of-range cluster rejected");

    image_destroy(&img);
}

/* 8. Path edge cases and limits. */
static void test_paths(void)
{
    fat_image_t img;
    fake_dev_t dev;
    fat32_volume_t vol;
    fat32_dir_entry_t entry;
    uint32_t dir;
    char deep[3 * 34];
    char too_long[257];
    size_t pos = 0;

    printf("\n=== Test: path resolution ===\n");

    image_create(&img, IMG_BPS, IMG_SPC, IMG_MIN_CLUSTERS, IMG_NFATS,
                 IMG_RESERVED, "FAT32", 0);
    image_add_file(&img, img.root_cluster, NULL, "FILE.TXT", "root", 4);
    dir = image_add_dir(&img, img.root_cluster, "DIR", "DIR");
    image_add_file(&img, dir, NULL, "INNER.TXT", "inner", 5);
    fake_init(&dev, &img, 512);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK, "mount path image");

    TEST_ASSERT_EQ(fat32_lookup(&vol, "/", &entry), FAT32_OK, "\"/\" resolves");
    TEST_ASSERT(entry.attributes & 0x10, "\"/\" is a directory");
    TEST_ASSERT_EQ(fat32_lookup(&vol, "//", &entry), FAT32_OK,
                   "\"//\" resolves");
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/FILE.TXT/", &entry), FAT32_OK,
                   "trailing slash skipped");
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/.", &entry), FAT32_OK,
                   "\".\" resolves to the current directory");
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/..", &entry), FAT32_OK,
                   "\"..\" at root stays at root");
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/DIR/../FILE.TXT", &entry), FAT32_OK,
                   "\"dir/../file\" resolves");
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/DIR/./INNER.TXT", &entry), FAT32_OK,
                   "\".\" inside a path is skipped");
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/DIR/..", &entry), FAT32_OK,
                   "\"..\" resolves through the '..' entry");
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/DIR/../DIR/INNER.TXT", &entry),
                   FAT32_OK, "parent then child again");

    for (int i = 0; i < 33; i++) {
        deep[pos++] = '.';
        deep[pos++] = '/';
    }
    deep[pos] = '\0';
    TEST_ASSERT_EQ(fat32_lookup(&vol, deep, &entry), FAT32_ERR_TOO_DEEP,
                   "33 components exceed the depth limit");

    memset(too_long, 'a', 256);
    too_long[256] = '\0';
    TEST_ASSERT_EQ(fat32_lookup(&vol, too_long, &entry), FAT32_ERR_NAME,
                   "a component longer than 255 is rejected");

    image_destroy(&img);
}

/* 9. Invalid BPBs are rejected before any unsafe read. */
static void test_invalid_bpb(void)
{
    fat_image_t img;
    fake_dev_t dev;
    fat32_volume_t vol;
    uint8_t *b;
    uint32_t metadata;

    printf("\n=== Test: invalid BPBs ===\n");

    image_create(&img, IMG_BPS, IMG_SPC, IMG_MIN_CLUSTERS, IMG_NFATS,
                 IMG_RESERVED, "FAT32", 0);
    fake_init(&dev, &img, 512);
    b = img.data;
    metadata = img.reserved + img.num_fats * img.fat_size;

    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK, "baseline mounts");

    put16(b + 11, 0);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_ERR_NOT_FAT32,
                   "bytes_per_sector 0 rejected");
    put16(b + 11, 8192);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_ERR_NOT_FAT32,
                   "bytes_per_sector 8192 rejected");
    put16(b + 11, IMG_BPS);

    b[13] = 0;
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_ERR_NOT_FAT32,
                   "sectors_per_cluster 0 rejected");
    b[13] = 3;
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_ERR_NOT_FAT32,
                   "sectors_per_cluster 3 rejected");
    b[13] = IMG_SPC;

    put16(b + 14, 0);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_ERR_NOT_FAT32,
                   "reserved sectors 0 rejected");
    put16(b + 14, IMG_RESERVED);

    b[16] = 0;
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_ERR_NOT_FAT32,
                   "num_fats 0 rejected");
    b[16] = IMG_NFATS;

    put32(b + 36, 0);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_ERR_NOT_FAT32,
                   "fat_size 0 rejected");
    put32(b + 36, img.fat_size);

    put32(b + 44, 0);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_ERR_NOT_FAT32,
                   "root_cluster 0 rejected");
    put32(b + 44, img.cluster_count + 2);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_ERR_NOT_FAT32,
                   "root_cluster out of range rejected");
    put32(b + 44, img.root_cluster);

    put32(b + 32, metadata);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_ERR_NOT_FAT32,
                   "total sectors equal to the metadata rejected");
    put32(b + 32, metadata - 1);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_ERR_NOT_FAT32,
                   "total sectors below the metadata rejected");
    put32(b + 32, img.total_sectors);

    /* Non-zero tot_sec16 takes precedence over tot_sec32. */
    put16(b + 19, 100);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_ERR_NOT_FAT32,
                   "tot_sec16 takes precedence over tot_sec32");
    put16(b + 19, 0);

    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK,
                   "baseline mounts again after restoring the BPB");

    image_destroy(&img);
}

/* 10. Active FAT selection through ext_flags. */
static void test_active_fat(void)
{
    fat_image_t img;
    fake_dev_t dev;
    fat32_volume_t vol;
    fat32_file_t file;
    const char payload[] = "second FAT is active";
    uint8_t out[sizeof(payload)];
    uint32_t first;
    size_t got = 0;

    printf("\n=== Test: active FAT selection ===\n");

    image_create(&img, IMG_BPS, IMG_SPC, IMG_MIN_CLUSTERS, 2, IMG_RESERVED,
                 "FAT32", 0x80 | 1);
    first = image_add_file(&img, img.root_cluster, NULL, "ACTIVE.BIN", payload,
                           sizeof(payload));
    /* Wreck FAT 0; the mount must use FAT 1. */
    image_fat_set(&img, 0, 0, 0x12345678);
    image_fat_set(&img, 0, 1, 0);
    image_fat_set(&img, 0, first, FAT_BAD);

    fake_init(&dev, &img, 512);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK,
                   "mirroring disabled, active FAT 1 mounts");
    TEST_ASSERT_EQ(vol.active_fat, 1, "active FAT recorded");
    TEST_ASSERT_EQ(fat32_open(&vol, "/ACTIVE.BIN", &file), FAT32_OK,
                   "open through the active FAT");
    TEST_ASSERT_EQ(fat32_read(&file, out, sizeof(out), &got), FAT32_OK,
                   "read through the active FAT");
    TEST_ASSERT(memcmp(out, payload, sizeof(payload)) == 0,
                "active FAT content");

    put32(img.data + 40, 0x80 | 2);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_ERR_NOT_FAT32,
                   "active FAT index >= num_fats rejected");

    image_destroy(&img);
}

/* ------------------------------------------------------------------ */
/* Write-path helpers and tests                                        */
/* ------------------------------------------------------------------ */

static int read_whole(fat32_volume_t *vol, const char *path, uint8_t *buf,
                      size_t cap, size_t *out_len)
{
    fat32_file_t file;
    size_t total = 0;
    int rc = fat32_open(vol, path, &file);

    if (rc != FAT32_OK)
        return rc;

    while (total < cap) {
        size_t got = 0;

        rc = fat32_read(&file, buf + total, cap - total, &got);
        if (rc != FAT32_OK)
            return rc;
        total += got;
        if (got == 0)
            break;
    }
    *out_len = total;
    return FAT32_OK;
}

static uint32_t image_free_clusters(const fat_image_t *img)
{
    uint32_t free_count = 0;

    for (uint32_t c = 2; c < img->cluster_count + 2; c++)
        if (image_fat_get(img, 0, c) == 0)
            free_count++;
    return free_count;
}

/* Pointer to a linear 32-byte slot in a directory chain (flat image). */
static uint8_t *image_slot_at(fat_image_t *img, uint32_t dir,
                             uint32_t linear)
{
    uint32_t cluster = dir;
    uint32_t index = linear / img->cluster_bytes;

    for (uint32_t i = 0; i < index; i++) {
        cluster = image_fat_get(img, 0, cluster);
        if (cluster >= 0x0FFFFFF8)
            return NULL;
    }
    return image_cluster_ptr(img, cluster) + (linear % img->cluster_bytes);
}

/* Verify the LFN slots preceding a created short entry. */
static bool lfn_chain_ok(fat_image_t *img, const fat32_dir_entry_t *entry,
                         const char *name)
{
    const size_t len = strlen(name);
    const uint32_t count = (uint32_t)((len + 12) / 13);
    uint8_t *short_slot =
        image_slot_at(img, entry->dir_cluster, entry->entry_offset);
    uint8_t checksum;

    if (!short_slot || count == 0)
        return false;

    checksum = image_checksum(short_slot);
    for (uint32_t i = 1; i <= count; i++) {
        uint8_t *slot = image_slot_at(img, entry->dir_cluster,
                                     entry->entry_offset - i * 32);
        const uint8_t ord = (uint8_t)i;

        if (!slot)
            return false;
        if (slot[11] != 0x0F)
            return false;
        if ((slot[0] & 0x3F) != ord)
            return false;
        if (((slot[0] & 0x40) != 0) != (i == count))
            return false;
        if (slot[13] != checksum)
            return false;
    }
    return true;
}

/* 11. Write/read back 1, 511, 512, 513 and 10 clusters. */
static void test_write_readback(void)
{
    static const size_t sizes[] = { 1, 511, 512, 513, 5120 };
    fat_image_t img;
    fake_dev_t dev;
    fat32_volume_t vol;
    fat32_dir_entry_t entry;
    fat32_file_t file;
    uint8_t expected[8192];
    uint8_t out[8192];
    size_t expected_len = 0;
    uint32_t seed = 1;

    printf("\n=== Test: write and read back ===\n");

    image_create(&img, IMG_BPS, IMG_SPC, IMG_MIN_CLUSTERS, IMG_NFATS,
                 IMG_RESERVED, "FAT32", 0);
    fake_init(&dev, &img, 512);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK, "mount write image");
    TEST_ASSERT_EQ(fat32_create(&vol, vol.root_cluster, "GROW.BIN", 0x20,
                                &entry), FAT32_OK, "create GROW.BIN");
    TEST_ASSERT_EQ(fat32_open_entry(&vol, &entry, &file), FAT32_OK,
                   "open created entry");

    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        const size_t old_len = expected_len;
        size_t done = 0;

        for (size_t i = 0; i < sizes[s]; i++) {
            expected[expected_len++] = (uint8_t)(seed * 37 + 11);
            seed++;
        }

        TEST_ASSERT_EQ(fat32_write(&file, expected + old_len, sizes[s],
                                   &done), FAT32_OK, "write chunk");
        TEST_ASSERT_EQ(done, sizes[s], "write chunk length");

        {
            size_t got = 0;

            memset(out, 0, sizeof(out));
            TEST_ASSERT_EQ(read_whole(&vol, "/GROW.BIN", out, sizeof(out),
                                      &got), FAT32_OK, "read whole file");
            TEST_ASSERT_EQ(got, expected_len, "read length matches");
            TEST_ASSERT(memcmp(out, expected, expected_len) == 0,
                        "read content matches every byte");
        }
    }

    TEST_ASSERT_EQ(fat32_lookup(&vol, "/GROW.BIN", &entry), FAT32_OK,
                   "lookup grown file");
    TEST_ASSERT_EQ(entry.size, expected_len, "on-disk size updated");
    image_destroy(&img);
}

/* 12. Overwrite inside a file, append at EOF, reject pos > size. */
static void test_write_overwrite_append(void)
{
    fat_image_t img;
    fake_dev_t dev;
    fat32_volume_t vol;
    fat32_dir_entry_t entry;
    fat32_file_t file;
    uint8_t out[64];
    size_t got = 0;
    size_t done = 0;

    printf("\n=== Test: overwrite, append, pos > size ===\n");

    image_create(&img, IMG_BPS, IMG_SPC, IMG_MIN_CLUSTERS, IMG_NFATS,
                 IMG_RESERVED, "FAT32", 0);
    fake_init(&dev, &img, 512);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK, "mount edit image");
    TEST_ASSERT_EQ(fat32_create(&vol, vol.root_cluster, "EDIT.TXT", 0x20,
                                &entry), FAT32_OK, "create EDIT.TXT");
    TEST_ASSERT_EQ(fat32_open_entry(&vol, &entry, &file), FAT32_OK,
                   "open EDIT.TXT");
    TEST_ASSERT_EQ(fat32_write(&file, "hello world", 11, &done), FAT32_OK,
                   "write initial content");
    TEST_ASSERT_EQ(done, 11, "initial length");

    file.pos = 6;
    TEST_ASSERT_EQ(fat32_write(&file, "WORLD", 5, &done), FAT32_OK,
                   "overwrite inside the file");
    TEST_ASSERT_EQ(read_whole(&vol, "/EDIT.TXT", out, sizeof(out), &got),
                   FAT32_OK, "read after overwrite");
    TEST_ASSERT_EQ(got, 11, "overwrite kept the size");
    TEST_ASSERT(memcmp(out, "hello WORLD", 11) == 0, "overwrite content");

    file.pos = file.size;
    TEST_ASSERT_EQ(fat32_write(&file, "!!", 2, &done), FAT32_OK,
                   "append at EOF");
    TEST_ASSERT_EQ(read_whole(&vol, "/EDIT.TXT", out, sizeof(out), &got),
                   FAT32_OK, "read after append");
    TEST_ASSERT_EQ(got, 13, "append grew the size");
    TEST_ASSERT(memcmp(out, "hello WORLD!!", 13) == 0, "append content");

    file.pos = file.size + 10;
    TEST_ASSERT_EQ(fat32_write(&file, "x", 1, &done), FAT32_ERR_INVALID,
                   "pos > size is rejected");
    TEST_ASSERT_EQ(done, 0, "rejected write did nothing");

    image_destroy(&img);
}

/* 13. mkdir, nested create, "." and ".." contents, readdir. */
static void test_mkdir_nested(void)
{
    fat_image_t img;
    fake_dev_t dev;
    fat32_volume_t vol;
    fat32_dir_entry_t sub;
    fat32_dir_entry_t deep;
    fat32_dir_entry_t entry;
    fat32_dir_entry_t list[8];
    uint8_t *cluster;
    size_t count = 0;

    printf("\n=== Test: mkdir and nested paths ===\n");

    image_create(&img, IMG_BPS, IMG_SPC, IMG_MIN_CLUSTERS, IMG_NFATS,
                 IMG_RESERVED, "FAT32", 0);
    fake_init(&dev, &img, 512);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK, "mount mkdir image");

    TEST_ASSERT_EQ(fat32_mkdir(&vol, vol.root_cluster, "SUB", &sub), FAT32_OK,
                   "mkdir SUB");
    TEST_ASSERT(sub.attributes & 0x10, "SUB is a directory");
    TEST_ASSERT_EQ(fat32_create(&vol, sub.first_cluster, "INNER.TXT", 0x20,
                                &entry), FAT32_OK, "create file inside SUB");
    TEST_ASSERT_EQ(fat32_mkdir(&vol, sub.first_cluster, "DEEP", &deep),
                   FAT32_OK, "mkdir DEEP inside SUB");
    TEST_ASSERT_EQ(fat32_create(&vol, deep.first_cluster, "X.TXT", 0x20,
                                &entry), FAT32_OK, "create file inside DEEP");

    TEST_ASSERT_EQ(fat32_lookup(&vol, "/SUB/INNER.TXT", &entry), FAT32_OK,
                   "nested lookup");
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/SUB/DEEP/X.TXT", &entry), FAT32_OK,
                   "deep nested lookup");

    cluster = image_cluster_ptr(&img, sub.first_cluster);
    TEST_ASSERT(cluster[0] == '.' && cluster[11] == 0x10,
                "SUB has a '.' directory entry");
    TEST_ASSERT_EQ(get32(cluster + 26), sub.first_cluster,
                   "'.' points at SUB");
    TEST_ASSERT(cluster[32] == '.' && cluster[33] == '.' &&
                cluster[32 + 11] == 0x10, "SUB has a '..' entry");
    TEST_ASSERT_EQ(get32(cluster + 32 + 26), 0,
                   "'..' of a root child is 0");

    cluster = image_cluster_ptr(&img, deep.first_cluster);
    TEST_ASSERT_EQ(get32(cluster + 32 + 26), sub.first_cluster,
                   "'..' points at the parent");

    TEST_ASSERT_EQ(fat32_readdir(&vol, "/SUB", list, 8, &count), FAT32_OK,
                   "readdir SUB");
    TEST_ASSERT_EQ(count, 2, "readdir SUB count (no dot entries)");
    TEST_ASSERT(has_name(list, count, "INNER.TXT"), "readdir sees INNER.TXT");
    TEST_ASSERT(has_name(list, count, "DEEP"), "readdir sees DEEP");

    image_destroy(&img);
}

/* 14. Unlink removes the short and LFN entries and frees the chain. */
static void test_unlink(void)
{
    fat_image_t img;
    fake_dev_t dev;
    fat32_volume_t vol;
    fat32_dir_entry_t entry;
    fat32_dir_entry_t dir;
    fat32_file_t file;
    const char *name = "A long unlink name.dat";
    uint8_t payload[1200];
    size_t done = 0;
    uint32_t first;
    uint32_t clusters = 0;

    printf("\n=== Test: unlink ===\n");

    for (size_t i = 0; i < sizeof(payload); i++)
        payload[i] = (uint8_t)(i * 3 + 1);

    image_create(&img, IMG_BPS, IMG_SPC, IMG_MIN_CLUSTERS, IMG_NFATS,
                 IMG_RESERVED, "FAT32", 0);
    fake_init(&dev, &img, 512);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK, "mount unlink image");
    TEST_ASSERT_EQ(fat32_create(&vol, vol.root_cluster, name, 0x20, &entry),
                   FAT32_OK, "create long-named file");
    TEST_ASSERT_EQ(fat32_open_entry(&vol, &entry, &file), FAT32_OK,
                   "open for writing");
    TEST_ASSERT_EQ(fat32_write(&file, payload, sizeof(payload), &done),
                   FAT32_OK, "write multi-cluster file");
    TEST_ASSERT_EQ(fat32_lookup(&vol, name, &entry), FAT32_OK,
                   "lookup the written file");
    first = entry.first_cluster;
    TEST_ASSERT(first >= 2, "written file has a first cluster");
    for (uint32_t c = first; c != 0 && c < 0x0FFFFFF8;) {
        uint32_t next = image_fat_get(&img, 0, c);

        clusters++;
        c = next >= 0x0FFFFFF8 ? 0 : next;
    }
    TEST_ASSERT(clusters >= 2, "file has several clusters");

    TEST_ASSERT_EQ(fat32_mkdir(&vol, vol.root_cluster, "DIR", &dir), FAT32_OK,
                   "create a directory to unlink");
    TEST_ASSERT_EQ(fat32_unlink(&vol, vol.root_cluster, "DIR"),
                   FAT32_ERR_IS_DIR, "unlink of a directory is rejected");
    TEST_ASSERT_EQ(fat32_unlink(&vol, vol.root_cluster, "NOPE"),
                   FAT32_ERR_NOT_FOUND, "unlink of a missing name");

    TEST_ASSERT_EQ(fat32_unlink(&vol, vol.root_cluster, name), FAT32_OK,
                   "unlink the long-named file");
    TEST_ASSERT_EQ(fat32_lookup(&vol, name, &entry), FAT32_ERR_NOT_FOUND,
                   "name is gone after unlink");
    TEST_ASSERT_EQ(image_fat_get(&img, 0, first), 0, "chain is freed");

    {
        const uint32_t lfn_count = (uint32_t)((strlen(name) + 12) / 13);
        bool all_deleted = true;

        for (uint32_t i = 0; i <= lfn_count; i++) {
            uint8_t *slot = image_slot_at(&img, entry.dir_cluster,
                                          entry.entry_offset - i * 32);

            if (!slot || slot[0] != 0xE5)
                all_deleted = false;
        }
        TEST_ASSERT(all_deleted, "short and LFN entries are marked 0xE5");
    }

    image_destroy(&img);
}

/* 15. Truncate frees the chain and empties the file. */
static void test_truncate(void)
{
    fat_image_t img;
    fake_dev_t dev;
    fat32_volume_t vol;
    fat32_dir_entry_t entry;
    fat32_file_t file;
    uint32_t chain[8];
    uint32_t count = 0;
    uint8_t payload[1500];
    uint8_t out[16];
    size_t done = 0;
    size_t got = 0;

    printf("\n=== Test: truncate ===\n");

    memset(payload, 0x5A, sizeof(payload));
    image_create(&img, IMG_BPS, IMG_SPC, IMG_MIN_CLUSTERS, IMG_NFATS,
                 IMG_RESERVED, "FAT32", 0);
    fake_init(&dev, &img, 512);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK, "mount trunc image");
    TEST_ASSERT_EQ(fat32_create(&vol, vol.root_cluster, "TRUNC.BIN", 0x20,
                                &entry), FAT32_OK, "create TRUNC.BIN");
    TEST_ASSERT_EQ(fat32_open_entry(&vol, &entry, &file), FAT32_OK,
                   "open TRUNC.BIN");
    TEST_ASSERT_EQ(fat32_write(&file, payload, sizeof(payload), &done),
                   FAT32_OK, "write 1500 bytes");

    TEST_ASSERT_EQ(fat32_lookup(&vol, "/TRUNC.BIN", &entry), FAT32_OK,
                   "lookup before truncate");
    for (uint32_t c = entry.first_cluster;
         c != 0 && c < 0x0FFFFFF8 && count < 8;) {
        uint32_t next = image_fat_get(&img, 0, c);

        chain[count++] = c;
        c = next >= 0x0FFFFFF8 ? 0 : next;
    }
    TEST_ASSERT_EQ(count, 3, "three clusters before truncate");

    TEST_ASSERT_EQ(fat32_truncate(&vol, &entry), FAT32_OK, "truncate");
    TEST_ASSERT_EQ(entry.size, 0, "entry size zeroed");
    TEST_ASSERT_EQ(entry.first_cluster, 0, "entry cluster zeroed");
    for (uint32_t i = 0; i < count; i++)
        TEST_ASSERT_EQ(image_fat_get(&img, 0, chain[i]), 0,
                       "truncated cluster freed");

    TEST_ASSERT_EQ(fat32_lookup(&vol, "/TRUNC.BIN", &entry), FAT32_OK,
                   "lookup after truncate");
    TEST_ASSERT_EQ(entry.size, 0, "on-disk size is zero");
    TEST_ASSERT_EQ(entry.first_cluster, 0, "on-disk cluster is zero");
    TEST_ASSERT_EQ(fat32_open(&vol, "/TRUNC.BIN", &file), FAT32_OK,
                   "open truncated file");
    TEST_ASSERT_EQ(fat32_read(&file, out, sizeof(out), &got), FAT32_OK,
                   "read truncated file");
    TEST_ASSERT_EQ(got, 0, "truncated file is empty");

    image_destroy(&img);
}

/* 16. Disk full: allocation failure leaves the file consistent. */
static void test_disk_full(void)
{
    fat_image_t img;
    fake_dev_t dev;
    fat32_volume_t vol;
    fat32_dir_entry_t entry;
    fat32_file_t file;
    uint8_t payload[1024];
    uint8_t out[64];
    size_t got = 0;
    size_t done = 0;

    printf("\n=== Test: disk full ===\n");

    memset(payload, 0x33, sizeof(payload));
    image_create(&img, IMG_BPS, IMG_SPC, IMG_MIN_CLUSTERS, IMG_NFATS,
                 IMG_RESERVED, "FAT32", 0);
    /* Leave exactly two data clusters free (3 and 4). */
    for (uint32_t c = 5; c < img.cluster_count + 2; c++)
        image_fat_set_all(&img, c, FAT_EOC);
    fake_init(&dev, &img, 512);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK, "mount full image");

    TEST_ASSERT_EQ(fat32_create(&vol, vol.root_cluster, "FILL.BIN", 0x20,
                                &entry), FAT32_OK, "create FILL.BIN");
    TEST_ASSERT_EQ(fat32_open_entry(&vol, &entry, &file), FAT32_OK,
                   "open FILL.BIN");
    TEST_ASSERT_EQ(fat32_write(&file, "A", 1, &done), FAT32_OK,
                   "write one byte");
    TEST_ASSERT_EQ(done, 1, "one byte written");

    TEST_ASSERT_EQ(fat32_write(&file, payload, sizeof(payload), &done),
                   FAT32_ERR_NO_SPACE, "large write fails with NO_SPACE");
    TEST_ASSERT_EQ(done, 0, "failed write wrote nothing");

    TEST_ASSERT_EQ(fat32_lookup(&vol, "/FILL.BIN", &entry), FAT32_OK,
                   "file still exists");
    TEST_ASSERT_EQ(entry.size, 1, "size unchanged after failure");
    TEST_ASSERT_EQ(read_whole(&vol, "/FILL.BIN", out, sizeof(out), &got),
                   FAT32_OK, "file still readable");
    TEST_ASSERT_EQ(got, 1, "one byte still readable");
    TEST_ASSERT(out[0] == 'A', "content preserved");
    TEST_ASSERT_EQ(image_free_clusters(&img), 1,
                   "the failed extension released its cluster");

    TEST_ASSERT_EQ(fat32_write(&file, "B", 1, &done), FAT32_OK,
                   "use the last free cluster");
    TEST_ASSERT_EQ(fat32_write(&file, payload, sizeof(payload), &done),
                   FAT32_ERR_NO_SPACE, "write fails when nothing is free");
    TEST_ASSERT_EQ(read_whole(&vol, "/FILL.BIN", out, sizeof(out), &got),
                   FAT32_OK, "file readable after the second failure");
    TEST_ASSERT_EQ(got, 2, "two bytes survive");

    image_destroy(&img);
}

/* 17. Freed clusters are reused; broken FSInfo never blocks allocation. */
static void test_alloc_reuse_and_fsinfo(void)
{
    fat_image_t img;
    fake_dev_t dev;
    fat32_volume_t vol;
    fat32_dir_entry_t entry;
    fat32_file_t file;
    uint8_t *fs;
    uint32_t first;
    size_t done = 0;

    printf("\n=== Test: allocation reuse and FSInfo ===\n");

    image_create(&img, IMG_BPS, IMG_SPC, IMG_MIN_CLUSTERS, IMG_NFATS,
                 IMG_RESERVED, "FAT32", 0);
    fake_init(&dev, &img, 512);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK, "mount reuse image");
    TEST_ASSERT_EQ(fat32_create(&vol, vol.root_cluster, "ONE.BIN", 0x20,
                                &entry), FAT32_OK, "create ONE.BIN");
    TEST_ASSERT_EQ(fat32_open_entry(&vol, &entry, &file), FAT32_OK,
                   "open ONE.BIN");
    TEST_ASSERT_EQ(fat32_write(&file, "x", 1, &done), FAT32_OK,
                   "allocate a cluster");
    first = file.first_cluster;
    TEST_ASSERT(first >= 2, "ONE.BIN got a cluster");
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/ONE.BIN", &entry), FAT32_OK,
                   "lookup ONE.BIN");
    TEST_ASSERT_EQ(fat32_truncate(&vol, &entry), FAT32_OK, "truncate ONE.BIN");
    TEST_ASSERT_EQ(image_fat_get(&img, 0, first), 0, "cluster freed");
    TEST_ASSERT_EQ(fat32_create(&vol, vol.root_cluster, "TWO.BIN", 0x20,
                                &entry), FAT32_OK, "create TWO.BIN");
    TEST_ASSERT_EQ(fat32_open_entry(&vol, &entry, &file), FAT32_OK,
                   "open TWO.BIN");
    TEST_ASSERT_EQ(fat32_write(&file, "y", 1, &done), FAT32_OK,
                   "allocate for TWO.BIN");
    TEST_ASSERT_EQ(file.first_cluster, first,
                   "the freed cluster is reused");
    image_destroy(&img);

    /* FSInfo fully invalidated. */
    image_create(&img, IMG_BPS, IMG_SPC, IMG_MIN_CLUSTERS, IMG_NFATS,
                 IMG_RESERVED, "FAT32", 0);
    fs = img.data + img.bps;
    put32(fs + 488, 0xFFFFFFFF);
    put32(fs + 492, 0xFFFFFFFF);
    fake_init(&dev, &img, 512);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK,
                   "mount with unknown FSInfo");
    TEST_ASSERT_EQ(fat32_create(&vol, vol.root_cluster, "A.BIN", 0x20,
                                &entry), FAT32_OK, "create with unknown hints");
    TEST_ASSERT_EQ(fat32_open_entry(&vol, &entry, &file), FAT32_OK,
                   "open A.BIN");
    TEST_ASSERT_EQ(fat32_write(&file, "a", 1, &done), FAT32_OK,
                   "allocate with unknown hints");
    TEST_ASSERT(file.first_cluster >= 2, "allocation still works");
    image_destroy(&img);

    /* Garbage FSInfo: zero free count, bogus next-free. */
    image_create(&img, IMG_BPS, IMG_SPC, IMG_MIN_CLUSTERS, IMG_NFATS,
                 IMG_RESERVED, "FAT32", 0);
    fs = img.data + img.bps;
    put32(fs + 488, 0);
    put32(fs + 492, 1); /* out of range: ignored by mount */
    fake_init(&dev, &img, 512);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK,
                   "mount with garbage FSInfo");
    TEST_ASSERT_EQ(fat32_create(&vol, vol.root_cluster, "B.BIN", 0x20,
                                &entry), FAT32_OK, "create despite zero count");
    TEST_ASSERT_EQ(fat32_open_entry(&vol, &entry, &file), FAT32_OK,
                   "open B.BIN");
    TEST_ASSERT_EQ(fat32_write(&file, "b", 1, &done), FAT32_OK,
                   "allocate despite zero count");
    TEST_ASSERT(file.first_cluster >= 2, "garbage hint did not break alloc");
    image_destroy(&img);
}

/* 18. FAT mirroring on and off. */
static void test_fat_mirroring_writes(void)
{
    fat_image_t img;
    fake_dev_t dev;
    fat32_volume_t vol;
    fat32_dir_entry_t entry;
    fat32_file_t file;
    uint32_t cluster;
    size_t done = 0;

    printf("\n=== Test: FAT mirroring on write ===\n");

    image_create(&img, IMG_BPS, IMG_SPC, IMG_MIN_CLUSTERS, IMG_NFATS,
                 IMG_RESERVED, "FAT32", 0);
    fake_init(&dev, &img, 512);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK, "mount mirrored");
    TEST_ASSERT_EQ(fat32_create(&vol, vol.root_cluster, "MIR.BIN", 0x20,
                                &entry), FAT32_OK, "create on mirrored image");
    TEST_ASSERT_EQ(fat32_open_entry(&vol, &entry, &file), FAT32_OK,
                   "open MIR.BIN");
    TEST_ASSERT_EQ(fat32_write(&file, "m", 1, &done), FAT32_OK,
                   "allocate on mirrored image");
    cluster = file.first_cluster;
    TEST_ASSERT(image_fat_get(&img, 0, cluster) >= 0x0FFFFFF8,
                "FAT 0 has the new chain entry");
    TEST_ASSERT(image_fat_get(&img, 1, cluster) >= 0x0FFFFFF8,
                "FAT 1 mirrors the entry");
    image_destroy(&img);

    image_create(&img, IMG_BPS, IMG_SPC, IMG_MIN_CLUSTERS, IMG_NFATS,
                 IMG_RESERVED, "FAT32", 0x80 | 0);
    fake_init(&dev, &img, 512);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK,
                   "mount with mirroring disabled");
    TEST_ASSERT_EQ(fat32_create(&vol, vol.root_cluster, "NOMIR.BIN", 0x20,
                                &entry), FAT32_OK, "create without mirroring");
    TEST_ASSERT_EQ(fat32_open_entry(&vol, &entry, &file), FAT32_OK,
                   "open NOMIR.BIN");
    TEST_ASSERT_EQ(fat32_write(&file, "n", 1, &done), FAT32_OK,
                   "allocate without mirroring");
    cluster = file.first_cluster;
    TEST_ASSERT(image_fat_get(&img, 0, cluster) >= 0x0FFFFFF8,
                "active FAT has the entry");
    TEST_ASSERT_EQ(image_fat_get(&img, 1, cluster), 0,
                   "inactive FAT is untouched");
    image_destroy(&img);
}

/* 19. Dirty bit: cleared during writes, set again afterwards. */
static void test_dirty_bit(void)
{
    fat_image_t img;
    fake_dev_t dev;
    fat32_volume_t vol;
    fat32_dir_entry_t entry;
    uint32_t fat1;

    printf("\n=== Test: dirty bit around an operation ===\n");

    image_create(&img, IMG_BPS, IMG_SPC, IMG_MIN_CLUSTERS, IMG_NFATS,
                 IMG_RESERVED, "FAT32", 0);
    /* Hard-error bit AND reserved top 4 bits set: all must survive toggling. */
    for (uint32_t f = 0; f < img.num_fats; f++)
        put32(img.data + image_fat_offset(&img, f, 1),
              0xA0000000u | 0x0FFFFFFFu | 0x04000000u);
    fake_init(&dev, &img, 512);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK, "mount dirty image");
    TEST_ASSERT(vol.hard_error, "hard-error bit seen at mount");

    TEST_ASSERT_EQ(fat32_create(&vol, vol.root_cluster, "DIRTY.BIN", 0x20,
                                &entry), FAT32_OK, "create DIRTY.BIN");
    TEST_ASSERT(dev.saw_dirty,
                "FAT[1] was observed with the clean bit cleared during writes");
    fat1 = get32(img.data + image_fat_offset(&img, 0, 1));
    TEST_ASSERT((fat1 & 0x08000000u) != 0, "clean bit restored afterwards");
    TEST_ASSERT((fat1 & 0x04000000u) != 0, "hard-error bit preserved");
    TEST_ASSERT_EQ(fat1 & 0xF0000000u, 0xA0000000u,
                   "top 4 reserved FAT32 bits preserved");
    TEST_ASSERT(!vol.dirty, "volume reports clean");
    image_destroy(&img);
}

/* 20. Short-name collisions produce unique ~N names with valid LFNs. */
static void test_short_name_collisions(void)
{
    static const char *names[] = {
        "longname.txt", "longname2.txt", "longname3.txt",
        "a very long name with spaces.txt"
    };
    fat_image_t img;
    fake_dev_t dev;
    fat32_volume_t vol;
    fat32_dir_entry_t entries[4];

    printf("\n=== Test: short-name collisions and LFN checksums ===\n");

    image_create(&img, IMG_BPS, IMG_SPC, IMG_MIN_CLUSTERS, IMG_NFATS,
                 IMG_RESERVED, "FAT32", 0);
    fake_init(&dev, &img, 512);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK, "mount name image");

    for (size_t i = 0; i < 4; i++) {
        TEST_ASSERT_EQ(fat32_create(&vol, vol.root_cluster, names[i], 0x20,
                                    &entries[i]), FAT32_OK, "create long name");
        TEST_ASSERT(lfn_chain_ok(&img, &entries[i], names[i]),
                    "LFN ordinals and checksum are correct");
        TEST_ASSERT_EQ(fat32_lookup(&vol, names[i], &entries[i]), FAT32_OK,
                       "created long name reads back");
        for (size_t j = 0; j < i; j++)
            TEST_ASSERT(strcmp(entries[i].short_name,
                               entries[j].short_name) != 0,
                        "generated short names are unique");
    }
    TEST_ASSERT(strchr(entries[0].short_name, '~') != NULL,
                "collision produced a ~N short name");

    /* A plain 8.3 name is stored directly, with no LFN in front of it. */
    {
        fat32_dir_entry_t plain;
        uint8_t *prev;

        TEST_ASSERT_EQ(fat32_create(&vol, vol.root_cluster, "ABC.TXT", 0x20,
                                    &plain), FAT32_OK, "create plain 8.3 name");
        TEST_ASSERT(strcmp(plain.short_name, "ABC.TXT") == 0,
                    "8.3 name stored as-is");
        prev = image_slot_at(&img, plain.dir_cluster, plain.entry_offset - 32);
        TEST_ASSERT(prev && prev[11] != 0x0F,
                    "no LFN entry precedes a plain 8.3 name");
    }

    image_destroy(&img);
}

/* 21. Creating many entries grows the directory chain. */
static void test_directory_growth(void)
{
    fat_image_t img;
    fake_dev_t dev;
    fat32_volume_t vol;
    fat32_dir_entry_t entry;
    char name[40];
    uint32_t clusters = 1;
    uint32_t c;

    printf("\n=== Test: directory growth ===\n");

    image_create(&img, IMG_BPS, IMG_SPC, IMG_MIN_CLUSTERS, IMG_NFATS,
                 IMG_RESERVED, "FAT32", 0);
    fake_init(&dev, &img, 512);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK, "mount growth image");

    for (int i = 0; i < 20; i++) {
        snprintf(name, sizeof(name), "file number %02d.dat", i);
        TEST_ASSERT_EQ(fat32_create(&vol, vol.root_cluster, name, 0x20,
                                    &entry), FAT32_OK, "create entry");
    }
    for (c = vol.root_cluster; c < 0x0FFFFFF8; c = image_fat_get(&img, 0, c)) {
        uint32_t next = image_fat_get(&img, 0, c);

        if (next >= 0x0FFFFFF8 || next == 0)
            break;
        clusters++;
    }
    TEST_ASSERT(clusters > 1, "root directory gained a cluster");

    for (int i = 0; i < 20; i++) {
        snprintf(name, sizeof(name), "/file number %02d.dat", i);
        TEST_ASSERT_EQ(fat32_lookup(&vol, name, &entry), FAT32_OK,
                       "grown directory still finds every name");
    }
    image_destroy(&img);
}

/* ------------------------------------------------------------------ */
/* Main                                                                */
/* ------------------------------------------------------------------ */

/* 22. Rename keeps the data chain and metadata, LFN and short names. */
static void test_rename(void)
{
    fat_image_t img;
    fake_dev_t dev;
    fat32_volume_t vol;
    fat32_dir_entry_t entry;
    fat32_dir_entry_t moved;
    fat32_file_t file;
    uint8_t payload[700];
    uint8_t readback[700];
    size_t done = 0;
    uint32_t first;

    printf("\n=== Test: rename ===\n");

    for (size_t i = 0; i < sizeof(payload); i++)
        payload[i] = (uint8_t)(i + 7);

    image_create(&img, IMG_BPS, IMG_SPC, IMG_MIN_CLUSTERS, IMG_NFATS,
                 IMG_RESERVED, "FAT32", 0);
    fake_init(&dev, &img, 512);
    TEST_ASSERT_EQ(fat32_mount(&vol, &dev.block), FAT32_OK, "mount rename image");
    TEST_ASSERT_EQ(fat32_create(&vol, vol.root_cluster, "old name.txt", 0x20,
                                &entry),
                   FAT32_OK, "create old name");
    TEST_ASSERT_EQ(fat32_open_entry(&vol, &entry, &file), FAT32_OK,
                   "open old name");
    TEST_ASSERT_EQ(fat32_write(&file, payload, sizeof(payload), &done),
                   FAT32_OK, "write payload");
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/old name.txt", &entry), FAT32_OK,
                   "lookup old name");
    first = entry.first_cluster;

    TEST_ASSERT_EQ(fat32_rename(&vol, "/old name.txt", "/new name.txt"),
                   FAT32_OK, "rename in root");
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/old name.txt", &entry),
                   FAT32_ERR_NOT_FOUND, "old name is gone");
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/new name.txt", &entry), FAT32_OK,
                   "new name exists");
    TEST_ASSERT_EQ((int)entry.first_cluster, (int)first, "chain kept");
    TEST_ASSERT_EQ((int)entry.size, (int)sizeof(payload), "size kept");

    TEST_ASSERT_EQ(fat32_open(&vol, "/new name.txt", &file), FAT32_OK,
                   "open renamed file");
    memset(readback, 0, sizeof(readback));
    TEST_ASSERT_EQ(fat32_read(&file, readback, sizeof(readback), &done),
                   FAT32_OK, "read renamed file");
    TEST_ASSERT_EQ((int)done, (int)sizeof(payload), "read the same length");
    TEST_ASSERT(memcmp(payload, readback, sizeof(payload)) == 0,
                "content survived rename");

    TEST_ASSERT_EQ(fat32_mkdir(&vol, vol.root_cluster, "SUB", &moved),
                   FAT32_OK, "create target dir");
    TEST_ASSERT_EQ(fat32_rename(&vol, "/new name.txt", "/SUB/moved.txt"),
                   FAT32_OK, "move into subdir");
    TEST_ASSERT_EQ(fat32_lookup(&vol, "/SUB/moved.txt", &moved), FAT32_OK,
                   "moved name exists");
    TEST_ASSERT_EQ((int)moved.first_cluster, (int)first, "chain kept on move");

    TEST_ASSERT_EQ(fat32_rename(&vol, "/SUB/moved.txt", "/SUB/moved.txt"),
                   FAT32_ERR_EXISTS, "rename onto itself is rejected");
    TEST_ASSERT_EQ(fat32_rename(&vol, "/missing.txt", "/x.txt"),
                   FAT32_ERR_NOT_FOUND, "rename missing name");
    TEST_ASSERT_EQ(fat32_rename(&vol, "/SUB/moved.txt", "/SUB"),
                   FAT32_ERR_EXISTS, "rename onto a directory is rejected");

    TEST_ASSERT_EQ(fat32_unlink(&vol, vol.root_cluster, "SUB/moved.txt"),
                   FAT32_ERR_NOT_FOUND, "unlink does not resolve paths");
    TEST_ASSERT_EQ(fat32_rename(&vol, "/SUB/moved.txt", "/back.txt"), FAT32_OK,
                   "move back to root");
    TEST_ASSERT_EQ(fat32_unlink(&vol, vol.root_cluster, "back.txt"), FAT32_OK,
                   "unlink the renamed file");
    TEST_ASSERT_EQ(image_fat_get(&img, 0, first), 0, "chain freed after unlink");

    image_destroy(&img);
}

int main(void)
{
    printf("FAT32 Driver Tests\n");
    printf("==================\n");

    test_basic();
    test_type_detection();
    test_dirty_and_fat0();
    test_fsinfo();
    test_lfn();
    test_sector_size_independence();
    test_corrupt_chains();
    test_paths();
    test_invalid_bpb();
    test_active_fat();
    test_write_readback();
    test_write_overwrite_append();
    test_mkdir_nested();
    test_unlink();
    test_truncate();
    test_disk_full();
    test_alloc_reuse_and_fsinfo();
    test_fat_mirroring_writes();
    test_dirty_bit();
    test_short_name_collisions();
    test_directory_growth();
    test_rename();

    printf("\n==================\n");
    printf("Results: %d passed, %d failed\n", tests_passed, tests_failed);

    return tests_failed > 0 ? 1 : 0;
}
