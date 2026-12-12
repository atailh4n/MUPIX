/**
 * Host-side tests for the read-only FAT32 core.
 *
 * These tests compile the REAL kernel/fs/fat32.c (plus the real block
 * layer) and drive it with in-memory fake block devices.  FAT32 images are
 * built programmatically below (BPB, FSInfo, FATs, directories, files) so
 * the suite needs no external tools and is fully reproducible.
 */

#include <kernel/fat32.h>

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
    put16(b + 510, 0x55AA);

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
    const fat_image_t *image;
} fake_dev_t;

static int fake_read(block_device_t *dev, uint64_t lba, uint32_t count,
                     void *buf)
{
    fake_dev_t *fake = dev->driver_data;
    const fat_image_t *img = fake->image;
    const uint64_t off = lba * dev->sector_size;
    const size_t want = (size_t)count * dev->sector_size;
    size_t avail;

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

static void fake_init(fake_dev_t *fake, const fat_image_t *img,
                      uint32_t sector_size)
{
    memset(fake, 0, sizeof(*fake));
    fake->block.name = "hda";
    fake->block.sector_size = sector_size;
    fake->block.sector_count = (img->bytes + sector_size - 1) / sector_size;
    fake->block.read = fake_read;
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
    TEST_ASSERT_EQ(fat32_open(&vol, "/LOOP.BIN", &file), FAT32_OK,
                   "open self-loop file");
    TEST_ASSERT(fat32_read(&file, out, sizeof(out), &got) < 0,
                "self-loop chain returns an error");
    TEST_ASSERT(got <= 512, "self-loop read stayed bounded");

    image_fat_set_all(&img, first, FAT_EOC); /* chain shorter than size */
    TEST_ASSERT_EQ(fat32_open(&vol, "/LOOP.BIN", &file), FAT32_OK,
                   "open short-chain file");
    TEST_ASSERT_EQ(fat32_read(&file, out, sizeof(out), &got),
                   FAT32_ERR_CORRUPT, "short chain is corruption");
    TEST_ASSERT_EQ(got, 0, "short chain read no complete buffer");

    image_fat_set_all(&img, first, img.cluster_count + 5); /* out of range */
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
/* Main                                                                */
/* ------------------------------------------------------------------ */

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

    printf("\n==================\n");
    printf("Results: %d passed, %d failed\n", tests_passed, tests_failed);

    return tests_failed > 0 ? 1 : 0;
}
