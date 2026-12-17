// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side tests for the kernel-side block-server client
 * (kernel/block/block_ipc.c).
 *
 * The suite compiles the REAL remote block device and the REAL block layer
 * (scripts/run_tests.sh) and drives them with a fake transport that plays
 * the server over an in-memory disk.  The transport callback is the only
 * piece that needs a real endpoint in the kernel, so everything above it --
 * request packing, reply validation, error mapping, counters and geometry
 * checks through block_read/block_write -- is exercised here.
 */

#include <block_ipc.h>
#include <kernel/block.h>
#include <kernel/block_ipc.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Test harness                                                        */
/* ------------------------------------------------------------------ */

static int tests_passed;
static int tests_failed;

#define TEST_ASSERT(cond, msg)                                                 \
    do {                                                                       \
        if (cond) {                                                            \
            printf("  PASS: %s\n", msg);                                        \
            tests_passed++;                                                    \
        } else {                                                               \
            printf("  FAIL: %s\n", msg);                                        \
            tests_failed++;                                                    \
        }                                                                      \
    } while (0)

/* ------------------------------------------------------------------ */
/* Fake server / transport                                             */
/* ------------------------------------------------------------------ */

#define FAKE_SECTORS 4096u /* 2 MiB of 512-byte sectors */
#define FAKE_SECTOR  512u

typedef struct fake_server {
    uint8_t disk[FAKE_SECTORS * FAKE_SECTOR];
    uint32_t calls;
    uint32_t last_op;
    uint64_t last_lba;
    uint32_t last_count;
    uint32_t last_len;
    int is_write;
    int fail_transport; /* the callback returns an error */
    int bad_status;     /* the server reports a device error */
    int short_reply;    /* the server reports one byte less */
} fake_server_t;

static fake_server_t fake;

static int fake_call(void *ctx, const uintptr_t request[4],
                     uintptr_t reply[4], void *buf, uint32_t len, int is_write)
{
    fake_server_t *f = ctx;

    f->calls++;
    f->last_op = (uint32_t)request[BLOCK_REQ_OP];
    f->last_lba = block_ipc_lba(request[BLOCK_REQ_LBA_HI],
                               request[BLOCK_REQ_LBA_LO]);
    f->last_count = (uint32_t)request[BLOCK_REQ_COUNT];
    f->last_len = len;
    f->is_write = is_write;

    if (f->fail_transport)
        return -1;

    reply[0] = reply[1] = reply[2] = reply[3] = 0;

    if (f->bad_status) {
        reply[BLOCK_REP_STATUS] = (uintptr_t)-5; /* -EIO from the server */
        return 0;
    }

    if (f->last_op == BLOCK_OP_READ)
        memcpy(buf, f->disk + f->last_lba * FAKE_SECTOR, len);
    else if (f->last_op == BLOCK_OP_WRITE)
        memcpy(f->disk + f->last_lba * FAKE_SECTOR, buf, len);

    reply[BLOCK_REP_STATUS] = 0;
    reply[BLOCK_REP_BYTES] = f->short_reply ? len - 1 : len;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Tests                                                               */
/* ------------------------------------------------------------------ */

static block_remote_t remote;

static void test_init_validation(void)
{
    block_remote_t bad;

    printf("\n=== Test: registration validation ===\n");

    TEST_ASSERT(block_remote_init(NULL, "x", 512, 8, fake_call, &fake) ==
                    BLOCK_ERR_INVALID,
                "NULL remote");
    TEST_ASSERT(block_remote_init(&bad, NULL, 512, 8, fake_call, &fake) ==
                    BLOCK_ERR_INVALID,
                "NULL name");
    TEST_ASSERT(block_remote_init(&bad, "x", 512, 8, NULL, &fake) ==
                    BLOCK_ERR_INVALID,
                "NULL transport");

    TEST_ASSERT(block_remote_init(&remote, "rda", FAKE_SECTOR, FAKE_SECTORS,
                                  fake_call, &fake) == BLOCK_OK,
                "remote device registers");
    TEST_ASSERT(block_find("rda") == &remote.block, "it is in the block list");
    TEST_ASSERT(remote.requests == 0 && remote.failures == 0,
                "counters start at zero");

    {
        block_remote_t dup;

        TEST_ASSERT(block_remote_init(&dup, "rda", FAKE_SECTOR, FAKE_SECTORS,
                                      fake_call, &fake) == BLOCK_ERR_DUPLICATE,
                    "duplicate name is rejected");
    }
}

static void test_read_write(void)
{
    uint8_t in[2 * FAKE_SECTOR];
    uint8_t out[2 * FAKE_SECTOR];

    printf("\n=== Test: read/write through the remote device ===\n");

    for (uint32_t i = 0; i < FAKE_SECTORS * FAKE_SECTOR; i++)
        fake.disk[i] = (uint8_t)(i * 13u + 1u);

    memset(in, 0, sizeof(in));
    TEST_ASSERT(block_read(&remote.block, 7, 2, in) == BLOCK_OK,
                "block_read succeeds");
    TEST_ASSERT(fake.calls == 1, "one exchange");
    TEST_ASSERT(fake.last_op == BLOCK_OP_READ, "READ op on the wire");
    TEST_ASSERT(fake.last_lba == 7 && fake.last_count == 2,
                "LBA and count on the wire");
    TEST_ASSERT(fake.last_len == 2 * FAKE_SECTOR, "byte length on the wire");
    TEST_ASSERT(!fake.is_write, "not marked as a write");
    TEST_ASSERT(memcmp(in, fake.disk + 7 * FAKE_SECTOR, sizeof(in)) == 0,
                "read data matches the disk");
    TEST_ASSERT(remote.requests == 1, "request counted");

    for (uint32_t i = 0; i < sizeof(out); i++)
        out[i] = (uint8_t)(i * 3u + 0x40u);
    TEST_ASSERT(block_write(&remote.block, 100, 2, out) == BLOCK_OK,
                "block_write succeeds");
    TEST_ASSERT(fake.calls == 2 && fake.last_op == BLOCK_OP_WRITE,
                "WRITE op on the wire");
    TEST_ASSERT(fake.is_write, "marked as a write");
    TEST_ASSERT(memcmp(fake.disk + 100 * FAKE_SECTOR, out, sizeof(out)) == 0,
                "written data reached the disk");
    TEST_ASSERT(remote.requests == 2, "second request counted");

    /* A 64-bit LBA travels as two 32-bit words. */
    {
        const uint64_t lba = 0x123456789ABull % FAKE_SECTORS;

        memset(in, 0, FAKE_SECTOR);
        TEST_ASSERT(block_read(&remote.block, lba, 1, in) == BLOCK_OK,
                    "read at a 64-bit-assembled LBA");
        TEST_ASSERT(fake.last_lba == lba, "LBA reassembled exactly");
    }
}

static void test_errors(void)
{
    uint8_t buf[FAKE_SECTOR];

    printf("\n=== Test: error mapping ===\n");

    fake.fail_transport = 1;
    TEST_ASSERT(block_read(&remote.block, 0, 1, buf) == BLOCK_ERR_IO,
                "transport failure is BLOCK_ERR_IO");
    TEST_ASSERT(remote.failures == 1, "failure counted");
    fake.fail_transport = 0;

    fake.bad_status = 1;
    TEST_ASSERT(block_read(&remote.block, 0, 1, buf) == -5,
                "the server's errno is passed through");
    TEST_ASSERT(remote.failures == 2, "device error counted");
    fake.bad_status = 0;

    fake.short_reply = 1;
    TEST_ASSERT(block_read(&remote.block, 0, 1, buf) == BLOCK_ERR_IO,
                "a short reply is an I/O error");
    TEST_ASSERT(remote.failures == 3, "short reply counted");
    fake.short_reply = 0;

    printf("\n=== Test: bounds without a transport call ===\n");
    {
        const uint32_t calls = fake.calls;

        /* 64 KiB is the cap: 129 sectors of 512 B are refused up front. */
        TEST_ASSERT(block_read(&remote.block, 0,
                               BLOCK_IPC_MAX_BYTES / FAKE_SECTOR + 1, buf) ==
                        BLOCK_ERR_RANGE,
                    "a request past the transfer cap is refused");
        TEST_ASSERT(fake.calls == calls,
                    "the transport was not called for it");
        TEST_ASSERT(block_read(&remote.block, 0, 0, buf) == BLOCK_OK,
                    "a zero-length request succeeds");
        TEST_ASSERT(fake.calls == calls,
                    "the transport was not called for it either");
    }
}

int main(void)
{
    printf("Block server client tests\n");
    printf("=========================\n");

    test_init_validation();
    test_read_write();
    test_errors();

    printf("\n=========================\n");
    printf("Results: %d passed, %d failed\n", tests_passed, tests_failed);

    return tests_failed > 0 ? 1 : 0;
}
