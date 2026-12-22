// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side tests for the FAT32 boot-sector probe (plan 0.10-03 B5).
 *
 * Compiles the REAL libs/libfat32/fat32.c and feeds fat32_probe_bpb() one
 * synthetic boot sector per vector: a valid volume plus every malformed
 * BPB the specification rejects (signature, bytes per sector, sectors per
 * cluster, FAT count, cluster count, root cluster, total/FAT size).
 */

#include <libfat32/fat32.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int tests_passed = 0;
static int tests_failed = 0;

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

#define TEST_ASSERT(cond, msg) TEST_ASSERT_EQ((cond) ? 1 : 0, 1, msg)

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

#define PROBE_CLUSTERS 70000u
#define PROBE_RESERVED 32u
#define PROBE_FAT_SIZE ((PROBE_CLUSTERS + 2) * 4u / 512u + 1u)

/* A minimal but complete FAT32 boot sector. */
static void make_bpb(uint8_t bpb[512])
{
    const uint32_t total = PROBE_RESERVED + 2u * PROBE_FAT_SIZE + PROBE_CLUSTERS;

    memset(bpb, 0, 512);
    bpb[0] = 0xEB;
    bpb[1] = 0x58;
    bpb[2] = 0x90;
    memcpy(bpb + 3, "MUPIX32 ", 8);
    put16(bpb + 11, 512);        /* bytes per sector */
    bpb[13] = 1;                /* sectors per cluster */
    put16(bpb + 14, PROBE_RESERVED);
    bpb[16] = 2;                /* number of FATs */
    put16(bpb + 19, 0);         /* total sectors 16: use the 32-bit field */
    bpb[21] = 0xF8;            /* media */
    put32(bpb + 32, total);      /* total sectors 32 */
    put32(bpb + 36, PROBE_FAT_SIZE);
    put32(bpb + 44, 2);          /* root cluster */
    put16(bpb + 48, 1);          /* FSInfo */
    bpb[66] = 0x29;
    put32(bpb + 67, 0x12345678u); /* volume serial */
    memcpy(bpb + 71, "MUPIXTEST  ", 11);
    memcpy(bpb + 82, "FAT32   ", 8);
    bpb[510] = 0x55;
    bpb[511] = 0xAA;
}

static void test_valid(void)
{
    uint8_t bpb[512];
    fat32_probe_t p;

    printf("\n=== Test: valid boot sector ===\n");
    make_bpb(bpb);
    TEST_ASSERT_EQ(fat32_probe_bpb(bpb, 512, &p), FAT32_OK, "valid BPB accepted");
    TEST_ASSERT_EQ(p.bytes_per_sector, 512, "bytes per sector");
    TEST_ASSERT_EQ(p.sectors_per_cluster, 1, "sectors per cluster");
    TEST_ASSERT_EQ(p.num_fats, 2, "FAT count");
    TEST_ASSERT_EQ(p.root_cluster, 2, "root cluster");
    TEST_ASSERT_EQ(p.volume_id, 0x12345678u, "volume serial at 0x43");
    TEST_ASSERT_EQ(p.media, 0xF8, "media descriptor");
    TEST_ASSERT(p.cluster_count >= 65525u, "cluster count is FAT32-sized");
    TEST_ASSERT_EQ(p.total_sectors,
                   PROBE_RESERVED + 2u * PROBE_FAT_SIZE + PROBE_CLUSTERS,
                   "total sectors");
}

static void test_signature(void)
{
    uint8_t bpb[512];
    fat32_probe_t p;

    printf("\n=== Test: boot signature ===\n");
    make_bpb(bpb);
    bpb[510] = 0;
    TEST_ASSERT_EQ(fat32_probe_bpb(bpb, 512, &p), FAT32_ERR_NOT_FAT32,
                   "missing 0x55 rejected");
    make_bpb(bpb);
    bpb[511] = 0;
    TEST_ASSERT_EQ(fat32_probe_bpb(bpb, 512, &p), FAT32_ERR_NOT_FAT32,
                   "missing 0xAA rejected");
    make_bpb(bpb);
    bpb[510] = 0xAA; /* reversed pair */
    bpb[511] = 0x55;
    TEST_ASSERT_EQ(fat32_probe_bpb(bpb, 512, &p), FAT32_ERR_NOT_FAT32,
                   "reversed signature rejected");
}

static void test_bytes_per_sector(void)
{
    static const uint16_t bad[] = { 0, 256, 513, 1024 + 1, 8192 };
    uint8_t bpb[512];
    fat32_probe_t p;

    printf("\n=== Test: bytes per sector ===\n");
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
    {
        make_bpb(bpb);
        put16(bpb + 11, bad[i]);
        TEST_ASSERT_EQ(fat32_probe_bpb(bpb, 512, &p), FAT32_ERR_NOT_FAT32,
                       "invalid bytes per sector rejected");
    }
    make_bpb(bpb);
    put16(bpb + 11, 4096);
    TEST_ASSERT_EQ(fat32_probe_bpb(bpb, 4096, &p), FAT32_OK,
                   "4096-byte sectors accepted");
}

static void test_sectors_per_cluster(void)
{
    uint8_t bpb[512];
    fat32_probe_t p;

    printf("\n=== Test: sectors per cluster ===\n");
    make_bpb(bpb);
    bpb[13] = 0;
    TEST_ASSERT_EQ(fat32_probe_bpb(bpb, 512, &p), FAT32_ERR_NOT_FAT32,
                   "zero rejected");
    make_bpb(bpb);
    bpb[13] = 3;
    TEST_ASSERT_EQ(fat32_probe_bpb(bpb, 512, &p), FAT32_ERR_NOT_FAT32,
                   "non power of two rejected");
    make_bpb(bpb);
    put16(bpb + 11, 1024);
    bpb[13] = 128; /* 1024 * 128 > 64 KiB */
    TEST_ASSERT_EQ(fat32_probe_bpb(bpb, 1024, &p), FAT32_ERR_NOT_FAT32,
                   "cluster larger than 64 KiB rejected");
}

static void test_fat_geometry(void)
{
    uint8_t bpb[512];
    fat32_probe_t p;

    printf("\n=== Test: FAT geometry ===\n");
    make_bpb(bpb);
    bpb[16] = 0;
    TEST_ASSERT_EQ(fat32_probe_bpb(bpb, 512, &p), FAT32_ERR_NOT_FAT32,
                   "no FATs rejected");
    make_bpb(bpb);
    put16(bpb + 14, 0);
    TEST_ASSERT_EQ(fat32_probe_bpb(bpb, 512, &p), FAT32_ERR_NOT_FAT32,
                   "zero reserved sectors rejected");
    make_bpb(bpb);
    put32(bpb + 32, 0);
    TEST_ASSERT_EQ(fat32_probe_bpb(bpb, 512, &p), FAT32_ERR_NOT_FAT32,
                   "zero total sectors rejected");
    make_bpb(bpb);
    put32(bpb + 36, 0);
    TEST_ASSERT_EQ(fat32_probe_bpb(bpb, 512, &p), FAT32_ERR_NOT_FAT32,
                   "zero FAT size rejected");
    make_bpb(bpb);
    put32(bpb + 32, PROBE_RESERVED + 2u * PROBE_FAT_SIZE);
    TEST_ASSERT_EQ(fat32_probe_bpb(bpb, 512, &p), FAT32_ERR_NOT_FAT32,
                   "no data clusters rejected");
}

static void test_cluster_count(void)
{
    uint8_t bpb[512];
    fat32_probe_t p;
    /* One cluster below the FAT32 threshold. */
    const uint32_t total = PROBE_RESERVED + 2u * PROBE_FAT_SIZE + 65524u;

    printf("\n=== Test: cluster count ===\n");
    make_bpb(bpb);
    put32(bpb + 32, total);
    TEST_ASSERT_EQ(fat32_probe_bpb(bpb, 512, &p), FAT32_ERR_NOT_FAT32,
                   "65524 clusters (FAT16 range) rejected");
    make_bpb(bpb);
    put32(bpb + 32, PROBE_RESERVED + 2u * PROBE_FAT_SIZE + 65525u);
    TEST_ASSERT_EQ(fat32_probe_bpb(bpb, 512, &p), FAT32_OK,
                   "65525 clusters accepted");
}

static void test_root_cluster(void)
{
    uint8_t bpb[512];
    fat32_probe_t p;

    printf("\n=== Test: root cluster ===\n");
    make_bpb(bpb);
    put32(bpb + 44, 0);
    TEST_ASSERT_EQ(fat32_probe_bpb(bpb, 512, &p), FAT32_ERR_NOT_FAT32,
                   "root cluster 0 rejected");
    make_bpb(bpb);
    put32(bpb + 44, 1);
    TEST_ASSERT_EQ(fat32_probe_bpb(bpb, 512, &p), FAT32_ERR_NOT_FAT32,
                   "root cluster 1 rejected");
}

static void test_bad_arguments(void)
{
    uint8_t bpb[512];
    fat32_probe_t p;

    printf("\n=== Test: arguments and device sector size ===\n");
    make_bpb(bpb);
    TEST_ASSERT_EQ(fat32_probe_bpb(NULL, 512, &p), FAT32_ERR_INVALID,
                   "NULL BPB rejected");
    TEST_ASSERT_EQ(fat32_probe_bpb(bpb, 512, NULL), FAT32_ERR_INVALID,
                   "NULL output rejected");
    TEST_ASSERT_EQ(fat32_probe_bpb(bpb, 0, &p), FAT32_ERR_INVALID,
                   "zero device sector size rejected");
    TEST_ASSERT_EQ(fat32_probe_bpb(bpb, 513, &p), FAT32_ERR_INVALID,
                   "non power-of-two device sector size rejected");
    TEST_ASSERT_EQ(fat32_probe_bpb(bpb, 8192, &p), FAT32_ERR_INVALID,
                   "oversized device sector size rejected");
}

int main(void)
{
    printf("FAT32 boot-sector probe tests (plan 0.10-03 B5)\n");
    test_valid();
    test_signature();
    test_bytes_per_sector();
    test_sectors_per_cluster();
    test_fat_geometry();
    test_cluster_count();
    test_root_cluster();
    test_bad_arguments();
    printf("\n=======================\n");
    printf("Results: %d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed == 0 ? 0 : 1;
}
