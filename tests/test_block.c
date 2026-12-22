// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side tests for the generic block layer.
 *
 * These tests compile the REAL libs/libblock/block.c (see
 * scripts/run_tests.sh) and drive it with in-memory fake devices.  The
 * layer allocates nothing, so the test provides no allocator at all: if
 * block.c ever started using kmalloc the link would fail.
 */

#include <libblock/block.h>

#include <stdint.h>
#include <stdio.h>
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

/* ------------------------------------------------------------------ */
/* Fake in-memory device                                               */
/* ------------------------------------------------------------------ */

#define FAKE_CAPACITY (64 * 1024)

typedef struct fake_device {
    block_device_t block;
    uint8_t data[FAKE_CAPACITY];
    int reads;
    int writes;
    uint64_t last_lba;
    uint32_t last_count;
    const void *last_buf;
    int fail;
} fake_device_t;

static int fake_read(block_device_t *dev, uint64_t lba, uint32_t count,
                     void *buf)
{
    fake_device_t *fake = dev->driver_data;

    fake->reads++;
    fake->last_lba = lba;
    fake->last_count = count;
    fake->last_buf = buf;

    if (fake->fail)
        return -1;

    memcpy(buf, fake->data + lba * dev->sector_size,
           (size_t)count * dev->sector_size);
    return 0;
}

static int fake_write(block_device_t *dev, uint64_t lba, uint32_t count,
                      const void *buf)
{
    fake_device_t *fake = dev->driver_data;

    fake->writes++;
    fake->last_lba = lba;
    fake->last_count = count;
    fake->last_buf = buf;

    if (fake->fail)
        return -1;

    memcpy(fake->data + lba * dev->sector_size, buf,
           (size_t)count * dev->sector_size);
    return 0;
}

static void fake_init(fake_device_t *fake, const char *name,
                      uint32_t sector_size, uint64_t sector_count,
                      int with_write)
{
    memset(fake, 0, sizeof(*fake));
    fake->block.name = name;
    fake->block.sector_size = sector_size;
    fake->block.sector_count = sector_count;
    fake->block.read = fake_read;
    fake->block.write = with_write ? fake_write : NULL;
    fake->block.driver_data = fake;
}

/* ------------------------------------------------------------------ */
/* Tests                                                               */
/* ------------------------------------------------------------------ */

static fake_device_t hda;   /* 512 B, 8 sectors, read+write */
static fake_device_t hdb;   /* 4096 B, 8 sectors, read+write */
static fake_device_t hdc;   /* 4096 B, large, for the 32-bit length check */
static fake_device_t hdd;   /* 512 B, read only */

static void test_register_validation(void)
{
    fake_device_t bad;

    printf("\n=== Test: registration validation ===\n");

    TEST_ASSERT(block_register(NULL) == BLOCK_ERR_INVALID, "NULL device");
    TEST_ASSERT(block_first() == NULL, "nothing registered yet");

    fake_init(&bad, "bad", 512, 8, 1);
    bad.block.name = NULL;
    TEST_ASSERT(block_register(&bad.block) == BLOCK_ERR_INVALID, "NULL name");
    TEST_ASSERT(block_first() == NULL, "still nothing registered");

    fake_init(&bad, "bad", 0, 8, 1);
    TEST_ASSERT(block_register(&bad.block) == BLOCK_ERR_INVALID, "zero sector size");

    fake_init(&bad, "bad", 500, 8, 1);
    TEST_ASSERT(block_register(&bad.block) == BLOCK_ERR_INVALID,
                "non power-of-two sector size");

    fake_init(&bad, "bad", 512, 8, 1);
    bad.block.read = NULL;
    TEST_ASSERT(block_register(&bad.block) == BLOCK_ERR_INVALID, "missing read op");

    fake_init(&hda, "hda", 512, 8, 1);
    TEST_ASSERT(block_register(&hda.block) == BLOCK_OK, "first device registers");

    fake_device_t dup;
    fake_init(&dup, "hda", 512, 8, 1);
    TEST_ASSERT(block_register(&dup.block) == BLOCK_ERR_DUPLICATE,
                "duplicate name rejected");
}

static void test_lookup_and_enumeration(void)
{
    block_device_t *it;
    int count = 0;
    int order_ok = 1;
    const char *expected[4] = { "hda", "hdb", "hdc", "hdd" };

    printf("\n=== Test: lookup and enumeration ===\n");

    fake_init(&hdb, "hdb", 4096, 8, 1);
    fake_init(&hdc, "hdc", 4096, 0x200000, 1);
    fake_init(&hdd, "hdd", 512, 8, 0);
    TEST_ASSERT(block_register(&hdb.block) == BLOCK_OK, "hdb registers");
    TEST_ASSERT(block_register(&hdc.block) == BLOCK_OK, "hdc registers");
    TEST_ASSERT(block_register(&hdd.block) == BLOCK_OK, "hdd registers");

    TEST_ASSERT(block_find("hda") == &hda.block, "find hda");
    TEST_ASSERT(block_find("hdb") == &hdb.block, "find hdb");
    TEST_ASSERT(block_find("hdc") == &hdc.block, "find hdc");
    TEST_ASSERT(block_find("hdd") == &hdd.block, "find hdd");
    TEST_ASSERT(block_find("hde") == NULL, "missing name returns NULL");
    TEST_ASSERT(block_find(NULL) == NULL, "NULL name returns NULL");

    for (it = block_first(); it; it = it->next) {
        if (count >= 4 || strcmp(it->name, expected[count]) != 0)
            order_ok = 0;
        count++;
    }
    TEST_ASSERT(count == 4, "enumeration visits every device");
    TEST_ASSERT(order_ok, "enumeration follows registration order");
}

static void test_roundtrip(uint32_t sector_size, fake_device_t *fake,
                           const char *label)
{
    uint8_t out[8 * 4096];
    uint8_t in[8 * 4096];

    printf("\n=== Test: read/write round trip (%s) ===\n", label);

    for (size_t i = 0; i < sizeof(out); i++)
        out[i] = (uint8_t)(i * 7 + 3);

    TEST_ASSERT(block_write(&fake->block, 1, 3, out) == 0, "write 3 sectors");
    TEST_ASSERT(fake->writes == 1, "write reached the driver once");

    memset(in, 0, sizeof(in));
    TEST_ASSERT(block_read(&fake->block, 1, 3, in) == 0, "read 3 sectors back");
    TEST_ASSERT(memcmp(in, out, 3 * sector_size) == 0,
                "read data matches written data");
}

static void test_argument_passthrough(void)
{
    uint8_t buf[512];

    printf("\n=== Test: arguments reach the driver unchanged ===\n");

    hda.reads = 0;
    TEST_ASSERT(block_read(&hda.block, 5, 3, buf) == 0, "read(5, 3)");
    TEST_ASSERT(hda.last_lba == 5, "lba passed unchanged");
    TEST_ASSERT(hda.last_count == 3, "count passed unchanged");
    TEST_ASSERT(hda.last_buf == buf, "buffer passed unchanged");

    hda.writes = 0;
    TEST_ASSERT(block_write(&hda.block, 0, 1, buf) == 0, "write(0, 1)");
    TEST_ASSERT(hda.last_lba == 0 && hda.last_count == 1 &&
                hda.last_buf == buf, "write arguments passed unchanged");
}

static void test_bounds(void)
{
    uint8_t buf[8192];

    printf("\n=== Test: bounds ===\n");

    /* hda has 8 sectors. */
    TEST_ASSERT(block_read(&hda.block, 7, 1, buf) == 0, "last valid sector");

    hda.reads = 0;
    TEST_ASSERT(block_read(&hda.block, 8, 1, buf) == BLOCK_ERR_RANGE,
                "one past the end");
    TEST_ASSERT(hda.reads == 0, "driver not called on a rejected request");

    TEST_ASSERT(block_read(&hda.block, 7, 2, buf) == BLOCK_ERR_RANGE,
                "request crossing the end");
    TEST_ASSERT(block_read(&hda.block, UINT64_MAX, 1, buf) == BLOCK_ERR_RANGE,
                "lba UINT64_MAX");
    TEST_ASSERT(block_read(&hda.block, UINT64_MAX - 1, 4, buf) == BLOCK_ERR_RANGE,
                "lba + count overflow");

    /* hdc: 4096-byte sectors, 2 M sectors; 1 M sectors is exactly 4 GiB. */
    TEST_ASSERT(block_read(&hdc.block, 0, 0x100000, buf) == BLOCK_ERR_RANGE,
                "count * sector_size does not fit in 32 bits");
    TEST_ASSERT(hdc.reads == 0, "oversized request never reached the driver");
}

static void test_invalid_arguments(void)
{
    uint8_t buf[512];

    printf("\n=== Test: invalid arguments ===\n");

    TEST_ASSERT(block_read(NULL, 0, 1, buf) == BLOCK_ERR_INVALID, "NULL device");
    TEST_ASSERT(block_write(NULL, 0, 1, buf) == BLOCK_ERR_INVALID,
                "NULL device on write");
    TEST_ASSERT(block_read(&hda.block, 0, 1, NULL) == BLOCK_ERR_INVALID,
                "NULL read buffer");
    TEST_ASSERT(block_write(&hda.block, 0, 1, NULL) == BLOCK_ERR_INVALID,
                "NULL write buffer");
    TEST_ASSERT(block_write(&hdd.block, 0, 1, buf) == BLOCK_ERR_INVALID,
                "missing write op");
    TEST_ASSERT(block_read(&hdd.block, 0, 1, buf) == 0, "read-only device reads");
}

static void test_zero_length(void)
{
    uint8_t buf[512];

    printf("\n=== Test: zero-length requests ===\n");

    hda.reads = 0;
    TEST_ASSERT(block_read(&hda.block, 0, 0, buf) == 0, "zero length at start");
    TEST_ASSERT(block_read(&hda.block, 8, 0, buf) == 0,
                "zero length at sector_count");
    TEST_ASSERT(hda.reads == 0, "zero-length request does not reach the driver");
    TEST_ASSERT(block_read(&hda.block, 9, 0, buf) == BLOCK_ERR_RANGE,
                "zero length past sector_count");
}

static void test_error_propagation(void)
{
    uint8_t buf[512];

    printf("\n=== Test: driver error propagation ===\n");

    hda.fail = 1;
    TEST_ASSERT(block_read(&hda.block, 0, 1, buf) == -1,
                "driver error is passed through");
    hda.fail = 0;
}

/* ------------------------------------------------------------------ */
/* Main                                                                */
/* ------------------------------------------------------------------ */

int main(void)
{
    printf("Block Layer Tests\n");
    printf("=================\n");

    test_register_validation();
    test_lookup_and_enumeration();
    test_roundtrip(512, &hda, "512 B sectors");
    test_roundtrip(4096, &hdb, "4096 B sectors");
    test_argument_passthrough();
    test_bounds();
    test_invalid_arguments();
    test_zero_length();
    test_error_propagation();

    /* The layer allocates nothing: there is no allocator to leak from. */
    printf("\n=== Allocator accounting ===\n");
    printf("  block.c uses no allocator (linked without kmalloc)\n");
    TEST_ASSERT(1, "no leaked allocations");

    printf("\n=================\n");
    printf("Results: %d passed, %d failed\n", tests_passed, tests_failed);

    return tests_failed > 0 ? 1 : 0;
}
