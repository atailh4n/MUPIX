// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side tests for the partition-table scanner.
 *
 * These tests compile the REAL libs/libblock/partition.c (plus the real
 * block layer) and feed it in-memory disk images: MBR with primaries and an
 * extended chain, protective MBR + GPT, corrupt GPT CRCs, a superfloppy, a
 * zeroed disk, entries past the end of the device and an EBR loop.
 */

#include <libblock/partition.h>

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
/* Little-endian builders                                             */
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

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)v);
    put32(p + 4, (uint32_t)(v >> 32));
}

/* ------------------------------------------------------------------ */
/* Fake in-memory block device                                        */
/* ------------------------------------------------------------------ */

typedef struct fake_device {
    block_device_t block;
    uint8_t *data;
    size_t bytes;
    int reads;
    int writes;
} fake_device_t;

static int fake_read(block_device_t *dev, uint64_t lba, uint32_t count,
                     void *buf)
{
    fake_device_t *fake = dev->driver_data;

    fake->reads++;
    memcpy(buf, fake->data + lba * dev->sector_size,
           (size_t)count * dev->sector_size);
    return 0;
}

static int fake_write(block_device_t *dev, uint64_t lba, uint32_t count,
                      const void *buf)
{
    fake_device_t *fake = dev->driver_data;

    fake->writes++;
    memcpy(fake->data + lba * dev->sector_size, buf,
           (size_t)count * dev->sector_size);
    return 0;
}

/* Allocate a zeroed image and wrap it in a fake device. */
static uint8_t *fake_init(fake_device_t *fake, uint64_t sectors,
                          uint32_t sector_size)
{
    uint8_t *data = calloc((size_t)sectors, sector_size);

    if (!data)
    {
        perror("calloc");
        exit(1);
    }

    memset(fake, 0, sizeof(*fake));
    fake->data = data;
    fake->bytes = (size_t)sectors * sector_size;
    fake->block.name = "hda";
    fake->block.sector_size = sector_size;
    fake->block.sector_count = sectors;
    fake->block.read = fake_read;
    fake->block.write = fake_write;
    fake->block.driver_data = fake;
    return data;
}

static void fake_free(fake_device_t *fake)
{
    free(fake->data);
    fake->data = NULL;
}

/* ------------------------------------------------------------------ */
/* Image builders                                                     */
/* ------------------------------------------------------------------ */

static void mbr_signature(uint8_t *sector)
{
    sector[510] = 0x55;
    sector[511] = 0xAA;
}

static void mbr_entry(uint8_t *sector, int index, uint8_t status, uint8_t type,
                      uint32_t start, uint32_t count)
{
    uint8_t *entry = sector + 446 + index * 16;

    memset(entry, 0, 16);
    entry[0] = status;
    entry[4] = type;
    put32(entry + 8, start);
    put32(entry + 12, count);
}

/* A minimal FAT BPB in the first sector of @p. */
static void make_bpb(uint8_t *p)
{
    memset(p, 0, 512);
    p[0] = 0xEB;
    p[1] = 0x3C;
    p[2] = 0x90;
    put16(p + 11, 512);  /* bytes per sector */
    p[13] = 1;          /* sectors per cluster */
    put16(p + 14, 32);  /* reserved sectors */
    p[16] = 2;          /* number of FATs */
    put32(p + 32, 4096); /* total sectors (32-bit) */
    put32(p + 36, 16);   /* sectors per FAT */
    put32(p + 44, 2);    /* root cluster */
    p[510] = 0x55;
    p[511] = 0xAA;
}

/* ------------------------------------------------------------------ */
/* GPT builder (mirrors the on-disk format, CRC included)              */
/* ------------------------------------------------------------------ */

#define GPT_SECTORS       16384u
#define GPT_ENTRY_COUNT   128u
#define GPT_ENTRY_SIZE    128u
#define GPT_ENTRIES_LBA   2u
#define GPT_ENTRIES_BYTES (GPT_ENTRY_COUNT * GPT_ENTRY_SIZE)

#define GPT_GUID_ESP \
    { 0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11, \
      0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B }
#define GPT_GUID_BASIC \
    { 0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44, \
      0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7 }
#define GPT_GUID_OTHER \
    { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, \
      0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x01 }

typedef struct gpt_spec {
    const uint8_t *guid;
    uint64_t first;
    uint64_t last;
    const char *name;
    const uint8_t *unique; /* optional unique partition GUID */
} gpt_spec_t;

/* Test-side CRC32: same polynomial, independent implementation. */
static uint32_t test_crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;

    for (size_t i = 0; i < len; i++)
    {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return crc ^ 0xFFFFFFFFu;
}

static void gpt_entry(uint8_t *entry, const gpt_spec_t *spec)
{
    memset(entry, 0, GPT_ENTRY_SIZE);
    memcpy(entry, spec->guid, 16);
    if (spec->unique)
        memcpy(entry + 16, spec->unique, 16);
    put64(entry + 32, spec->first);
    put64(entry + 40, spec->last);
    put32(entry + 48, 0); /* attributes */

    /* ASCII name as UTF-16LE. */
    for (size_t i = 0; spec->name[i] && i < 35; i++)
        put16(entry + 56 + i * 2, (uint16_t)spec->name[i]);
}

/*
 * Build a protective MBR and a GPT on @img.  @bad_header_crc stores a
 * wrong header CRC; @bad_entries_crc stores a wrong entries CRC (and the
 * header CRC is then recomputed over the wrong value so only the entries
 * check can fail).
 */
static void gpt_build(uint8_t *img, const gpt_spec_t *specs, size_t n,
                      bool bad_header_crc, bool bad_entries_crc)
{
    uint8_t *mbr = img;
    uint8_t *header = img + 512;
    uint8_t *entries = img + GPT_ENTRIES_LBA * 512;
    uint32_t entries_crc;
    uint32_t header_crc;

    /* Protective MBR: one 0xEE entry covering the disk. */
    mbr_entry(mbr, 0, 0, 0xEE, 1, GPT_SECTORS - 1);
    mbr_signature(mbr);

    for (size_t i = 0; i < n; i++)
        gpt_entry(entries + i * GPT_ENTRY_SIZE, &specs[i]);

    entries_crc = test_crc32(entries, GPT_ENTRIES_BYTES);

    memset(header, 0, 512);
    memcpy(header, "EFI PART", 8);
    put32(header + 8, 0x00010000); /* revision 1.0 */
    put32(header + 12, 92);        /* header size */
    put64(header + 24, 1);         /* current LBA */
    put64(header + 32, GPT_SECTORS - 1);
    put64(header + 40, 34);        /* first usable */
    put64(header + 48, GPT_SECTORS - 34);
    for (int i = 0; i < 16; i++)
        header[56 + i] = (uint8_t)(0xA0 + i); /* disk GUID */
    put64(header + 72, GPT_ENTRIES_LBA);
    put32(header + 80, GPT_ENTRY_COUNT);
    put32(header + 84, GPT_ENTRY_SIZE);
    put32(header + 88, bad_entries_crc ? entries_crc ^ 1u : entries_crc);

    header_crc = test_crc32(header, 92);
    if (bad_header_crc)
        header_crc ^= 1u;
    put32(header + 16, header_crc);
}

/* ------------------------------------------------------------------ */
/* Tests                                                              */
/* ------------------------------------------------------------------ */

static void scan(fake_device_t *fake, partition_t *parts, size_t max,
                 size_t *count)
{
    const int rc = partition_scan(&fake->block, parts, max, count);

    TEST_ASSERT_EQ(rc, PARTITION_OK, "scan completes");
}

static void test_type_helpers(void)
{
    printf("\n=== Test: type helpers ===\n");

    TEST_ASSERT(partition_type_is_fat(0x01), "0x01 is FAT");
    TEST_ASSERT(partition_type_is_fat(0x04), "0x04 is FAT");
    TEST_ASSERT(partition_type_is_fat(0x06), "0x06 is FAT");
    TEST_ASSERT(partition_type_is_fat(0x0E), "0x0E is FAT");
    TEST_ASSERT(partition_type_is_fat(0x0B), "0x0B is FAT");
    TEST_ASSERT(partition_type_is_fat(0x0C), "0x0C is FAT");
    TEST_ASSERT(!partition_type_is_fat(0x83), "0x83 is not FAT");
    TEST_ASSERT(partition_type_is_fat32(0x0B), "0x0B is FAT32");
    TEST_ASSERT(partition_type_is_fat32(0x0C), "0x0C is FAT32");
    TEST_ASSERT(!partition_type_is_fat32(0x06), "0x06 is not FAT32");
}

static void test_mbr_single(void)
{
    fake_device_t fake;
    partition_t parts[PARTITION_MAX];
    size_t count = 0;
    uint8_t *img = fake_init(&fake, 8192, 512);

    printf("\n=== Test: MBR with one FAT32 partition ===\n");

    mbr_entry(img, 0, 0x80, 0x0C, 2048, 2048);
    mbr_signature(img);

    scan(&fake, parts, PARTITION_MAX, &count);
    TEST_ASSERT_EQ(count, 1, "one partition");
    TEST_ASSERT_EQ(parts[0].start_lba, 2048, "start LBA");
    TEST_ASSERT_EQ(parts[0].sector_count, 2048, "sector count");
    TEST_ASSERT_EQ(parts[0].type, 0x0C, "type 0x0C");
    TEST_ASSERT(!parts[0].is_gpt, "flagged as MBR");
    TEST_ASSERT(parts[0].label[0] == '\0', "MBR has no label");

    fake_free(&fake);
}

static void test_mbr_four_primaries(void)
{
    fake_device_t fake;
    partition_t parts[PARTITION_MAX];
    size_t count = 0;
    uint8_t *img = fake_init(&fake, 8192, 512);

    printf("\n=== Test: four MBR primaries ===\n");

    mbr_entry(img, 0, 0x80, 0x0C, 2048, 1024);
    mbr_entry(img, 1, 0x00, 0x83, 4096, 512);
    mbr_entry(img, 2, 0x00, 0x06, 5000, 100);
    mbr_entry(img, 3, 0x00, 0x0B, 6000, 200);
    mbr_signature(img);

    scan(&fake, parts, PARTITION_MAX, &count);
    TEST_ASSERT_EQ(count, 4, "four partitions");
    TEST_ASSERT_EQ(parts[0].start_lba, 2048, "entry 0 start");
    TEST_ASSERT_EQ(parts[1].start_lba, 4096, "entry 1 start");
    TEST_ASSERT_EQ(parts[2].start_lba, 5000, "entry 2 start");
    TEST_ASSERT_EQ(parts[3].start_lba, 6000, "entry 3 start");
    TEST_ASSERT_EQ(parts[0].type, 0x0C, "entry 0 type");
    TEST_ASSERT_EQ(parts[1].type, 0x83, "entry 1 type");
    TEST_ASSERT_EQ(parts[2].type, 0x06, "entry 2 type");
    TEST_ASSERT_EQ(parts[3].type, 0x0B, "entry 3 type");

    /* The caller's capacity is respected. */
    count = 0;
    scan(&fake, parts, 2, &count);
    TEST_ASSERT_EQ(count, 2, "capacity limit stores two");

    fake_free(&fake);
}

static void test_mbr_extended(void)
{
    fake_device_t fake;
    partition_t parts[PARTITION_MAX];
    size_t count = 0;
    uint8_t *img = fake_init(&fake, 16384, 512);

    printf("\n=== Test: extended partition chain ===\n");

    /* MBR: extended partition at 2048. */
    mbr_entry(img, 0, 0x00, 0x05, 2048, 8192);
    mbr_signature(img);

    /* EBR 1 at 2048: logical at 2048+63, next EBR at 2048+1024. */
    {
        uint8_t *ebr = img + 2048 * 512;

        mbr_entry(ebr, 0, 0x00, 0x0C, 63, 1000);
        mbr_entry(ebr, 1, 0x00, 0x05, 1024, 2000);
        mbr_signature(ebr);
    }

    /* EBR 2 at 3072: logical at 3072+64, no next. */
    {
        uint8_t *ebr = img + 3072 * 512;

        mbr_entry(ebr, 0, 0x00, 0x06, 64, 500);
        mbr_signature(ebr);
    }

    scan(&fake, parts, PARTITION_MAX, &count);
    TEST_ASSERT_EQ(count, 2, "two logical partitions");
    TEST_ASSERT_EQ(parts[0].start_lba, 2111, "logical 1 is EBR-relative");
    TEST_ASSERT_EQ(parts[0].sector_count, 1000, "logical 1 count");
    TEST_ASSERT_EQ(parts[0].type, 0x0C, "logical 1 type");
    TEST_ASSERT_EQ(parts[1].start_lba, 3136, "logical 2 is EBR-relative");
    TEST_ASSERT_EQ(parts[1].type, 0x06, "logical 2 type");

    fake_free(&fake);
}

static void test_gpt(void)
{
    static const uint8_t esp[16] = GPT_GUID_ESP;
    static const uint8_t basic[16] = GPT_GUID_BASIC;
    static const uint8_t other[16] = GPT_GUID_OTHER;
    const gpt_spec_t specs[] = {
        { esp, 2048, 4095, "EFI System", NULL },
        { basic, 4096, 8191, "Data", NULL },
        { other, 8192, 12287, "FAT data", NULL },
    };
    fake_device_t fake;
    partition_t parts[PARTITION_MAX];
    size_t count = 0;
    uint8_t *img = fake_init(&fake, GPT_SECTORS, 512);

    printf("\n=== Test: protective MBR + GPT ===\n");

    gpt_build(img, specs, 3, false, false);
    make_bpb(img + 8192 * 512); /* the unknown-GUID entry carries a FAT BPB */

    scan(&fake, parts, PARTITION_MAX, &count);
    TEST_ASSERT_EQ(count, 3, "three GPT partitions");
    TEST_ASSERT(parts[0].is_gpt && parts[1].is_gpt && parts[2].is_gpt,
                "all flagged as GPT");
    TEST_ASSERT_EQ(parts[0].start_lba, 2048, "ESP start");
    TEST_ASSERT_EQ(parts[0].sector_count, 2048, "ESP count (last-first+1)");
    TEST_ASSERT_EQ(parts[0].type, PARTITION_TYPE_GPT_ESP, "ESP type hint");
    TEST_ASSERT(strcmp(parts[0].label, "EFI System") == 0, "ESP name");
    TEST_ASSERT_EQ(parts[1].start_lba, 4096, "basic data start");
    TEST_ASSERT_EQ(parts[1].type, PARTITION_TYPE_GPT_BASIC,
                    "basic data type hint");
    TEST_ASSERT(strcmp(parts[1].label, "Data") == 0, "basic data name");
    TEST_ASSERT_EQ(parts[2].type, PARTITION_TYPE_GPT_UNKNOWN,
                    "unknown GUID type");
    TEST_ASSERT(partition_bpb_at(&fake.block, parts[2].start_lba),
                "unknown-GUID partition still has a FAT BPB");

    fake_free(&fake);
}

#define GPT_GUID_UNIQUE_P1 \
    { 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10, 0x11, \
      0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19 }

static void test_identity(void)
{
    static const uint8_t basic[16] = GPT_GUID_BASIC;
    static const uint8_t unique[16] = GPT_GUID_UNIQUE_P1;
    fake_device_t fake;
    partition_t parts[PARTITION_MAX];
    partition_disk_t disk;
    size_t count;
    char text[64];
    uint8_t *img;

    printf("\n=== Test: disk and partition identity ===\n");

    /* MBR: the 0x1B8 signature plus the primary slot numbers. */
    img = fake_init(&fake, 8192, 512);
    mbr_signature(img);
    put32(img + 0x1B8, 0xDEADBEEFu);
    mbr_entry(img, 0, 0, 0x0C, 100, 200);
    mbr_entry(img, 2, 0, 0x0B, 400, 300);
    count = 0;
    memset(&disk, 0, sizeof(disk));
    TEST_ASSERT_EQ(partition_scan_ex(&fake.block, parts, PARTITION_MAX,
                                     &count, &disk),
                   PARTITION_OK, "MBR scan with disk info");
    TEST_ASSERT_EQ(count, 2, "two MBR primaries");
    TEST_ASSERT_EQ(disk.mbr_signature, 0xDEADBEEFu, "MBR disk signature");
    TEST_ASSERT(!disk.is_gpt, "MBR disk is not GPT");
    TEST_ASSERT_EQ(parts[0].part_index, 1, "first primary slot");
    TEST_ASSERT_EQ(parts[1].part_index, 3, "third primary slot");
    TEST_ASSERT_EQ(parts[0].disk_signature, 0xDEADBEEFu,
                   "partition carries the disk signature");
    TEST_ASSERT(partition_partuuid(&parts[0], text, sizeof(text)) == 11 &&
                    strcmp(text, "deadbeef-01") == 0,
                "MBR PARTUUID text of slot 1");
    TEST_ASSERT(partition_partuuid(&parts[1], text, sizeof(text)) == 11 &&
                    strcmp(text, "deadbeef-03") == 0,
                "MBR PARTUUID text of slot 3");
    fake_free(&fake);

    /* GPT: disk GUID from the header, unique GUID from the entry. */
    const gpt_spec_t specs[] = { { basic, 2048, 4095, "Data", unique } };
    img = fake_init(&fake, GPT_SECTORS, 512);
    gpt_build(img, specs, 1, false, false);
    count = 0;
    memset(&disk, 0, sizeof(disk));
    TEST_ASSERT_EQ(partition_scan_ex(&fake.block, parts, PARTITION_MAX,
                                     &count, &disk),
                   PARTITION_OK, "GPT scan with disk info");
    TEST_ASSERT_EQ(count, 1, "one GPT partition");
    TEST_ASSERT(disk.is_gpt, "disk reports GPT");
    TEST_ASSERT_EQ(disk.mbr_signature, 0, "no MBR signature on GPT");
    TEST_ASSERT(memcmp(disk.gpt_disk_guid, img + 512 + 56, 16) == 0,
                "disk GUID comes from the GPT header");
    TEST_ASSERT(memcmp(parts[0].part_guid, unique, 16) == 0,
                "raw unique partition GUID");
    TEST_ASSERT(memcmp(parts[0].disk_guid, disk.gpt_disk_guid, 16) == 0,
                "partition carries the disk GUID");
    TEST_ASSERT_EQ(parts[0].part_index, 1, "GPT entry number");
    TEST_ASSERT(partition_partuuid(&parts[0], text, sizeof(text)) == 36 &&
                    strcmp(text, "0d0c0b0a-0f0e-1110-1213-141516171819") == 0,
                "GPT PARTUUID text is the canonical GUID");
    TEST_ASSERT(partition_guid_to_string(unique, text, 16) < 0,
                "GUID text needs room for the whole string");
    fake_free(&fake);
}

static void test_gpt_bad_crc(void){
    static const uint8_t esp[16] = GPT_GUID_ESP;
    const gpt_spec_t specs[] = { { esp, 2048, 4095, "EFI System", NULL } };
    fake_device_t fake;
    partition_t parts[PARTITION_MAX];
    size_t count = 0;
    uint8_t *img;
    int rc;

    printf("\n=== Test: GPT CRC validation ===\n");

    img = fake_init(&fake, GPT_SECTORS, 512);
    gpt_build(img, specs, 1, true, false);
    count = 123;
    rc = partition_scan(&fake.block, parts, PARTITION_MAX, &count);
    TEST_ASSERT_EQ(rc, PARTITION_ERR_CORRUPT, "bad header CRC rejected");
    TEST_ASSERT_EQ(count, 0, "no partitions from a bad header");
    fake_free(&fake);

    img = fake_init(&fake, GPT_SECTORS, 512);
    gpt_build(img, specs, 1, false, true);
    count = 123;
    rc = partition_scan(&fake.block, parts, PARTITION_MAX, &count);
    TEST_ASSERT_EQ(rc, PARTITION_ERR_CORRUPT, "bad entries CRC rejected");
    TEST_ASSERT_EQ(count, 0, "no partitions from bad entries");
    fake_free(&fake);
}

static void test_superfloppy_and_zeroed(void)
{
    fake_device_t fake;
    partition_t parts[PARTITION_MAX];
    size_t count = 0;
    uint8_t *img = fake_init(&fake, 4096, 512);

    printf("\n=== Test: superfloppy and zeroed disk ===\n");

    make_bpb(img);
    TEST_ASSERT(partition_bpb_at(&fake.block, 0), "BPB detected at LBA 0");
    scan(&fake, parts, PARTITION_MAX, &count);
    TEST_ASSERT_EQ(count, 0, "superfloppy reports no partitions");

    memset(img, 0, 4096 * 512);
    TEST_ASSERT(!partition_bpb_at(&fake.block, 0), "no BPB on a zeroed disk");
    scan(&fake, parts, PARTITION_MAX, &count);
    TEST_ASSERT_EQ(count, 0, "zeroed disk reports no partitions");

    TEST_ASSERT(!partition_bpb_at(&fake.block, 999999),
                "BPB probe past the device is false");

    fake_free(&fake);
}

static void test_mbr_out_of_range(void)
{
    fake_device_t fake;
    partition_t parts[PARTITION_MAX];
    size_t count = 0;
    uint8_t *img = fake_init(&fake, 8192, 512);

    printf("\n=== Test: MBR entries outside the device ===\n");

    mbr_entry(img, 0, 0x00, 0x0C, 8000, 1000); /* crosses the end */
    mbr_entry(img, 1, 0x00, 0x0C, 9000, 10);   /* starts past the end */
    mbr_entry(img, 2, 0x00, 0x0C, 8192, 1);    /* exactly one past */
    mbr_signature(img);

    scan(&fake, parts, PARTITION_MAX, &count);
    TEST_ASSERT_EQ(count, 0, "out-of-range entries are skipped");

    /* The last sector is still a valid one-sector partition. */
    mbr_entry(img, 3, 0x00, 0x0C, 8191, 1);
    scan(&fake, parts, PARTITION_MAX, &count);
    TEST_ASSERT_EQ(count, 1, "last sector is in range");
    TEST_ASSERT_EQ(parts[0].start_lba, 8191, "last sector start");

    fake_free(&fake);
}

static void test_ebr_loop(void)
{
    fake_device_t fake;
    partition_t parts[PARTITION_MAX];
    size_t count = 0;
    uint8_t *img = fake_init(&fake, 8192, 512);

    printf("\n=== Test: EBR loop protection ===\n");

    mbr_entry(img, 0, 0x00, 0x05, 2048, 4096);
    mbr_signature(img);

    /* EBR 2048 -> EBR 3072 -> EBR 2048 (a cycle). */
    {
        uint8_t *ebr = img + 2048 * 512;

        mbr_entry(ebr, 0, 0x00, 0x0C, 63, 100);
        mbr_entry(ebr, 1, 0x00, 0x05, 1024, 1000);
        mbr_signature(ebr);
    }
    {
        uint8_t *ebr = img + 3072 * 512;

        mbr_entry(ebr, 0, 0x00, 0x06, 64, 100);
        mbr_entry(ebr, 1, 0x00, 0x05, 0, 1000); /* back to base + 0 */
        mbr_signature(ebr);
    }

    scan(&fake, parts, PARTITION_MAX, &count);
    TEST_ASSERT_EQ(count, 2, "each EBR contributes once");
    TEST_ASSERT_EQ(parts[0].start_lba, 2111, "first logical");
    TEST_ASSERT_EQ(parts[1].start_lba, 3136, "second logical");

    fake_free(&fake);
}

static void test_subdevice(void)
{
    fake_device_t fake;
    partition_t part;
    partition_subdev_t sub;
    uint8_t sector[512];
    uint8_t marker[512];
    uint8_t *img = fake_init(&fake, 8192, 512);

    printf("\n=== Test: partition sub-device ===\n");

    make_bpb(img + 2048 * 512);
    memset(&part, 0, sizeof(part));
    part.start_lba = 2048;
    part.sector_count = 1024;
    part.type = 0x0C;

    TEST_ASSERT_EQ(partition_subdev_init(&sub, &fake.block, &part),
                   PARTITION_OK, "sub-device initialised");
    TEST_ASSERT_EQ(sub.block.sector_count, 1024, "window size");
    TEST_ASSERT_EQ(sub.block.sector_size, 512, "inherits sector size");
    TEST_ASSERT(partition_bpb_at(&sub.block, 0),
                "BPB is at sector 0 of the window");

    TEST_ASSERT_EQ(block_read(&sub.block, 0, 1, sector), 0, "read window");
    TEST_ASSERT(memcmp(sector, img + 2048 * 512, 512) == 0,
                "window sector 0 is the partition start");

    marker[0] = 0x5A;
    marker[1] = 0xA5;
    TEST_ASSERT_EQ(block_write(&sub.block, 3, 1, marker), 0, "write window");
    TEST_ASSERT(memcmp(img + 2051 * 512, marker, 512) == 0,
                "write lands at the translated LBA");

    TEST_ASSERT(block_read(&sub.block, 1024, 1, sector) == BLOCK_ERR_RANGE,
                "window bound is enforced");

    part.start_lba = 8000;
    part.sector_count = 1000; /* past the end */
    TEST_ASSERT_EQ(partition_subdev_init(&sub, &fake.block, &part),
                   PARTITION_ERR_INVALID, "out-of-range window rejected");

    fake_free(&fake);
}

/* ------------------------------------------------------------------ */
/* Main                                                                */
/* ------------------------------------------------------------------ */

int main(void)
{
    printf("Partition Scanner Tests\n");
    printf("=======================\n");

    test_type_helpers();
    test_mbr_single();
    test_mbr_four_primaries();
    test_mbr_extended();
    test_gpt();
    test_identity();
    test_gpt_bad_crc();
    test_superfloppy_and_zeroed();
    test_mbr_out_of_range();
    test_ebr_loop();
    test_subdevice();

    printf("\n=======================\n");
    printf("Results: %d passed, %d failed\n", tests_passed, tests_failed);

    return tests_failed > 0 ? 1 : 0;
}
