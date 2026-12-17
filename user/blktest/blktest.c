// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/blktest/blktest.c - round-trip test for the user-space block server.
 *
 * Discovers blksrv by name (/services/block), or uses an explicit endpoint
 * descriptor given as argv[1], speaking the protocol in
 * libc/include/block_ipc.h:
 *
 *   - QUERY the geometry;
 *   - read sector 0 and verify the FAT BPB signature 0x55AA at offset 510;
 *   - write a pattern to the last sector, clear the buffer, read it back and
 *     compare;
 *   - a READ without a buffer is refused by the server.
 *
 * The data buffer is a 64 KiB DMA buffer (dma_create), mapped into this
 * process and sent to the server as a capability with every request.
 *
 * Prints PASS/FAIL per check; the exit status is the number of failures.
 * Without a running server it prints one clear error and exits 1.
 */
#include <block_ipc.h>
#include <device.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define TEST_BUF_SIZE (64u * 1024u)
#define TEST_WINDOW   (1024u * 1024u) /* largest shm object */
#define BPB_SECTORS   8u

static int g_ep = -1;
static uint8_t *g_buf;
static int g_failures;

static int check(int ok, const char *what)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        g_failures++;
    return ok;
}

/* Map an shm/DMA object into a free window (see blksrv/dev.h). */
static void *map_object(int fd)
{
    void *hint = mmap(0, TEST_WINDOW, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (hint == MAP_FAILED)
        return 0;
    if (munmap(hint, TEST_WINDOW) < 0)
        return 0;
    if (shm_map(fd, hint, SHM_WRITABLE) < 0)
        return 0;
    return hint;
}

/*
 * One request/reply exchange.  send() carries the buffer capability;
 * recv() takes the server's reply.  The endpoint is a rendezvous, so the
 * server answers before the next request is taken.
 */
static int request(uintptr_t op, uint64_t lba, uint32_t count, int cap,
                   uintptr_t rep[4])
{
    int reply_cap = -1;

    rep[0] = rep[1] = rep[2] = rep[3] = 0;
    if (send(g_ep, op, (uintptr_t)(lba >> 32), (uintptr_t)(uint32_t)lba,
             (uintptr_t)count, cap) < 0)
        return -1;
    if (recv(g_ep, rep, &reply_cap) < 0)
        return -1;
    if (reply_cap >= 0)
        close(reply_cap);
    return 0;
}

/* Decimal is not available for 64-bit values in this libc's printf: print
 * the sector count in hex, splitting only when the high word is set. */
static void print_u64(const char *label, uint64_t value)
{
    if (value >> 32)
        printf("%s%x:%x", label, (uint32_t)(value >> 32), (uint32_t)value);
    else
        printf("%s%x", label, (uint32_t)value);
}

static int parse_fd(const char *s)
{
    int v = 0;

    if (!s || !*s)
        return -1;
    for (; *s; s++) {
        if (*s < '0' || *s > '9')
            return -1;
        v = v * 10 + (*s - '0');
    }
    return v;
}

int main(int argc, char **argv)
{
    uintptr_t rep[4];
    uint32_t sector_size;
    uint64_t sector_count;
    uint64_t last_lba;
    int dma;
    uintptr_t dma_pa;
    static uint8_t pattern[4096];
    int ep;

    /*
     * No fixed descriptor is inherited any more: discover the server by
     * name.  An explicit descriptor is still accepted (argv[1]) for a
     * caller that holds one, e.g. a server.
     */
    if (argc > 1) {
        ep = parse_fd(argv[1]);
        if (ep < 0) {
            printf("blktest: usage: blktest [endpoint-fd]\n");
            return 1;
        }
        if (fcntl(ep, F_GETFL, 0) < 0) {
            printf("blktest: no block server on fd %d "
                   "(blksrv is started by the shell at boot)\n",
                   ep);
            return 1;
        }
    } else {
        ep = service_open("block", ACCESS_READ | ACCESS_WRITE);
        if (ep < 0) {
            printf("blktest: no block service (errno %d; "
                   "blksrv is started by the shell at boot)\n", errno);
            return 1;
        }
    }

    printf("blktest: block-server round trip\n");
    g_ep = ep;

    if (request(BLOCK_OP_QUERY, 0, 0, -1, rep) < 0) {
        printf("blktest: the block server does not answer\n");
        return 1;
    }
    if ((intptr_t)rep[BLOCK_REP_STATUS] != 0) {
        printf("blktest: the server has no block device (status %d)\n",
               (int)(intptr_t)rep[BLOCK_REP_STATUS]);
        return 1;
    }

    sector_size = (uint32_t)rep[BLOCK_REP_BYTES];
    sector_count = (uint64_t)(uint32_t)rep[BLOCK_REP_VALUE0] |
                   ((uint64_t)(uint32_t)rep[BLOCK_REP_VALUE1] << 32);

    printf("blktest: server: %d-byte sectors, ", (int)sector_size);
    print_u64("", sector_count);
    printf(" sectors\n");

    if (sector_size == 0 || sector_size > sizeof(pattern) ||
        sector_count == 0) {
        check(0, "sane geometry from QUERY");
        return g_failures;
    }

    dma = dma_create(TEST_BUF_SIZE);
    if (dma < 0) {
        printf("blktest: dma_create(%d) failed (errno %d): "
               "DMA buffers are a root capability\n",
               (int)TEST_BUF_SIZE, errno);
        return 1;
    }
    dma_pa = dma_phys(dma);
    if (dma_pa == (uintptr_t)-1) {
        printf("blktest: dma_phys failed (errno %d)\n", errno);
        close(dma);
        return 1;
    }
    g_buf = map_object(dma);
    if (!g_buf) {
        printf("blktest: cannot map the DMA buffer\n");
        close(dma);
        return 1;
    }

    /* --- sector 0: the FAT BPB signature ---------------------------- */
    memset(g_buf, 0, BPB_SECTORS * sector_size);
    if (request(BLOCK_OP_READ, 0, BPB_SECTORS, dma, rep) == 0 &&
        (intptr_t)rep[BLOCK_REP_STATUS] == 0 &&
        rep[BLOCK_REP_BYTES] == BPB_SECTORS * (uintptr_t)sector_size) {
        check(g_buf[510] == 0x55 && g_buf[511] == 0xAA,
              "sector 0 carries the FAT BPB signature 0x55AA");
    } else {
        check(0, "read sector 0 through the server");
    }

    /* --- last sector: write, read back, compare -------------------- */
    last_lba = sector_count - 1;
    for (uint32_t i = 0; i < sector_size; i++)
        pattern[i] = (uint8_t)(i * 7u + 3u);
    memcpy(g_buf, pattern, sector_size);

    if (request(BLOCK_OP_WRITE, last_lba, 1, dma, rep) == 0 &&
        (intptr_t)rep[BLOCK_REP_STATUS] == 0 &&
        rep[BLOCK_REP_BYTES] == sector_size) {
        check(1, "write the last sector through the server");
    } else {
        check(0, "write the last sector through the server");
    }

    memset(g_buf, 0, sector_size);
    if (request(BLOCK_OP_READ, last_lba, 1, dma, rep) == 0 &&
        (intptr_t)rep[BLOCK_REP_STATUS] == 0 &&
        rep[BLOCK_REP_BYTES] == sector_size) {
        check(memcmp(g_buf, pattern, sector_size) == 0,
              "read-back pattern matches");
    } else {
        check(0, "read the last sector back through the server");
    }

    /* --- the server validates: READ without a buffer -------------- */
    if (request(BLOCK_OP_READ, 0, 1, -1, rep) == 0)
        check((intptr_t)rep[BLOCK_REP_STATUS] == -EINVAL,
              "READ without a buffer is refused with EINVAL");
    else
        check(0, "READ without a buffer is answered");

    shm_unmap(g_buf);
    close(dma);

    printf("blktest: %s (%d failure(s))\n", g_failures ? "FAIL" : "PASS",
           g_failures);
    return g_failures;
}
