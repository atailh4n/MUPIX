// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/blktest/blktest.c - round-trip test for user-space block.v2 services.
 *
 * Tests either /services/block (default), a named modular driver service
 * (/services/block.<dev>), or an explicit endpoint descriptor over IPC v2
 * (BLOCK_V2_IPC_PROTO):
 *
 *   - QUERY geometry, flags and (dev_id, dev_gen, owner_gen) identity;
 *   - read sector 0 (DMA path) and verify the 0x55AA signature at offset 510;
 *   - only with --rw on a disposable/restorable disk, save, write, read-back,
 *     restore, flush, and verify both DMA (last sector) and plain SHM bounce
 *     with non-zero offset (sector N-2);
 *   - verify out-of-range LBA (-ERANGE), stale owner_gen (-ENODEV), and
 *     missing buffer capability (-EINVAL) are refused.
 */
#include <block_ipc.h>
#include <device.h>
#include <errno.h>
#include <fcntl.h>
#include <ipc.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define TEST_BUF_SIZE (64u * 1024u)
#define TEST_WINDOW   (1024u * 1024u) /* largest shm object */
#define BPB_SECTORS   8u
#define V2_TIMEOUT_NS (5000ULL * 1000000ULL)

static int g_failures;

static int check(int ok, const char *what)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        g_failures++;
    return ok;
}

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

static int v2_io(int ep, uint32_t op, uint64_t lba, uint64_t offset,
                 uint32_t sectors, uint32_t owner_gen, int cap_fd,
                 uint32_t rights, uint64_t *bytes_out)
{
    mupix_ipc_msg_t m;

    ipc_msg_init(&m, BLOCK_V2_IPC_PROTO);
    m.words[0] = block_v2_pack_req0(op, sectors);
    m.words[1] = lba;
    m.words[2] = offset;
    m.words[3] = owner_gen;
    m.cap_fd = cap_fd;
    m.cap_rights = rights;
    m.deadline_ns = V2_TIMEOUT_NS;

    if (ipc_call_v2(ep, &m) < 0)
        return errno ? -errno : -EIO;
    const int st = (int)(int64_t)m.words[0];
    if (bytes_out)
        *bytes_out = m.words[1];
    return st;
}

/*
 * BLK_LIST (plan 0.10-03 B4): the server enumerates its whole disk and its
 * partitions with identity.  Validate the ordering and the geometry against
 * the QUERY answer.
 */
static void run_list_test(int ep, uint32_t sector_size, uint64_t sector_count)
{
    const int shm = shm_create(sizeof(blk_list_t));
    blk_list_t *list = shm >= 0 ? map_object(shm) : 0;

    if (!check(shm >= 0 && list != 0, "allocate & map BLK_LIST buffer"))
        return;

    memset(list, 0, sizeof(*list));
    const int st = v2_io(ep, BLOCK_V2_OP_LIST, 0, 0, 0, 0, shm,
                        ACCESS_READ | ACCESS_WRITE, 0);
    if (st == -ENOSYS) {
        printf("blktest: BLK_LIST not supported by this server, skipped\n");
        shm_unmap(list);
        close(shm);
        return;
    }
    if (st != 0) {
        check(0, "BLK_LIST query");
        shm_unmap(list);
        close(shm);
        return;
    }

    check(blk_list_valid(list, BLK_LIST_MAX), "BLK_LIST header is valid");
    check(list->count >= 1, "BLK_LIST reports the whole disk");

    uint32_t count = list->count;
    if (count > BLK_LIST_MAX)
        count = BLK_LIST_MAX;

    if (count >= 1) {
        const blk_dev_info_t *d = &list->entries[0];

        check(d->index == 0 && d->start_lba == 0 && d->nsect == sector_count &&
                  d->sector_size == sector_size && d->dev[0] != '\0',
              "BLK_LIST entry 0 is the whole disk");
    }

    int sane = 1;
    for (uint32_t i = 1; i < count; i++) {
        const blk_dev_info_t *p = &list->entries[i];

        if (p->index != i || p->start_lba == 0 || p->nsect == 0 ||
            p->start_lba > sector_count ||
            p->nsect > sector_count - p->start_lba || p->dev[0] == '\0')
            sane = 0;
        for (uint32_t j = 0; j < i; j++) {
            if (strcmp(p->dev, list->entries[j].dev) == 0)
                sane = 0;
        }
        printf("blktest: list[%u] %s index=%u start=%u nsect=%u",
               (unsigned)i, p->dev, (unsigned)p->index,
               (unsigned)(uint32_t)p->start_lba,
               (unsigned)(uint32_t)p->nsect);
        print_u64(" sig=", p->disk_sig);
        printf("\n");
    }
    check(sane, "BLK_LIST partitions are ordered and inside the disk");

    shm_unmap(list);
    close(shm);
}

static int run_v2_test(int ep, const char *label, int owns_ep, int readonly)
{    static uint8_t orig_last[4096];
    static uint8_t orig_prev[4096];
    static uint8_t pattern[4096];
    static uint8_t pattern2[4096];
    mupix_ipc_msg_t m;

    printf("blktest: IPC v2 block-driver round trip (%s%s)\n",
           label, readonly ? ", read-only" : "");

    ipc_msg_init(&m, BLOCK_V2_IPC_PROTO);
    m.words[0] = block_v2_pack_req0(BLOCK_V2_OP_QUERY, 0u);
    m.deadline_ns = V2_TIMEOUT_NS;
    if (ipc_call_v2(ep, &m) < 0) {
        printf("blktest: %s does not answer (errno %d)\n", label, errno);
        if (owns_ep)
            close(ep);
        return 1;
    }
    if ((int64_t)m.words[0] != 0) {
        printf("blktest: the server has no block device (status %d)\n",
               (int)(int64_t)m.words[0]);
        if (owns_ep)
            close(ep);
        return 1;
    }

    const uint32_t sector_size = (uint32_t)(m.words[1] & 0xFFFFFFFFu);
    const uint32_t flags = (uint32_t)(m.words[1] >> 32);
    const uint64_t sector_count = m.words[2];
    const uint32_t dev_id = block_v2_id_dev_id(m.words[3]);
    const uint32_t owner_gen = block_v2_id_owner_gen(m.words[3]);
    if (flags & BLOCK_V2_FLAG_RO)
        readonly = 1;

    printf("blktest: v2 driver dev_id=%u owner_gen=%u %u-byte sectors, ",
           (unsigned)dev_id, (unsigned)owner_gen, (unsigned)sector_size);
    print_u64("", sector_count);
    printf(" sectors\n");

    check(dev_id > 0 && owner_gen > 0, "QUERY reports non-zero device identity");
    if (sector_size < 512 || sector_size > sizeof(pattern) ||
        sector_count < BPB_SECTORS) {
        check(0, "sane geometry from v2 QUERY");
        if (owns_ep)
            close(ep);
        return g_failures;
    }

    run_list_test(ep, sector_size, sector_count);

    /* 1. Zero-copy DMA path: sector 0 signature + non-destructive write/restore. */
    int dma = dma_create(TEST_BUF_SIZE);
    check(dma >= 0, "allocate 64 KiB DMA buffer");
    uint8_t *dma_buf = dma >= 0 ? map_object(dma) : 0;
    check(dma_buf != 0, "map DMA buffer");

    if (dma_buf) {
        uint64_t bytes = 0;

        memset(dma_buf, 0, BPB_SECTORS * sector_size);
        if (v2_io(ep, BLOCK_V2_OP_READ, 0, 0, BPB_SECTORS, owner_gen, dma,
                  ACCESS_READ | ACCESS_WRITE, &bytes) == 0 &&
            bytes == (uint64_t)BPB_SECTORS * sector_size) {
            check(dma_buf[510] == 0x55 && dma_buf[511] == 0xAA,
                  "v2 DMA read sector 0 carries 0x55AA signature");
        } else {
            check(0, "v2 DMA read sector 0");
        }

        if (!readonly && !g_failures) {
            const uint64_t last_lba = sector_count - 1;

            memset(dma_buf, 0, sector_size);
            if (check(v2_io(ep, BLOCK_V2_OP_READ, last_lba, 0, 1u, owner_gen,
                            dma, ACCESS_READ | ACCESS_WRITE, &bytes) == 0 &&
                          bytes == sector_size,
                      "v2 DMA save original last sector")) {
                memcpy(orig_last, dma_buf, sector_size);

                for (uint32_t i = 0; i < sector_size; i++)
                    pattern[i] = (uint8_t)(orig_last[i] ^ ((i * 11u + 5u) | 1u));
                memcpy(dma_buf, pattern, sector_size);

                check(v2_io(ep, BLOCK_V2_OP_WRITE, last_lba, 0, 1u, owner_gen,
                            dma, ACCESS_READ, &bytes) == 0 &&
                          bytes == sector_size,
                      "v2 DMA write last sector");

                memset(dma_buf, 0, sector_size);
                check(v2_io(ep, BLOCK_V2_OP_READ, last_lba, 0, 1u, owner_gen,
                            dma, ACCESS_READ | ACCESS_WRITE, &bytes) == 0 &&
                          memcmp(dma_buf, pattern, sector_size) == 0,
                      "v2 DMA read-back matches");

                memcpy(dma_buf, orig_last, sector_size);
                check(v2_io(ep, BLOCK_V2_OP_WRITE, last_lba, 0, 1u, owner_gen,
                            dma, ACCESS_READ, &bytes) == 0 &&
                          bytes == sector_size,
                      "v2 DMA restore original last sector");
                (void)v2_io(ep, BLOCK_V2_OP_FLUSH, 0, 0, 0, owner_gen, -1, 0, 0);

                memset(dma_buf, 0, sector_size);
                check(v2_io(ep, BLOCK_V2_OP_READ, last_lba, 0, 1u, owner_gen,
                            dma, ACCESS_READ | ACCESS_WRITE, &bytes) == 0 &&
                          memcmp(dma_buf, orig_last, sector_size) == 0,
                      "v2 DMA restored last sector matches original");
            }
        }

        shm_unmap(dma_buf);
    }
    if (dma >= 0)
        close(dma);

    /* 2. Plain non-DMA SHM bounce path with non-zero byte offset. */
    const unsigned shm_bytes = 1024u + sector_size;
    int shm = shm_create(shm_bytes);
    uint8_t *shm_buf = shm >= 0 ? map_object(shm) : 0;
    check(shm >= 0 && shm_buf != 0, "allocate & map plain SHM buffer");
    if (shm_buf) {
        uint64_t bytes = 0;

        if (!readonly && !g_failures) {
            const uint64_t lba2 = sector_count - 2;

            memset(shm_buf, 0, shm_bytes);
            if (check(v2_io(ep, BLOCK_V2_OP_READ, lba2, 1024, 1u, owner_gen,
                            shm, ACCESS_READ | ACCESS_WRITE, &bytes) == 0 &&
                          bytes == sector_size,
                      "v2 plain SHM save original sector N-2")) {
                memcpy(orig_prev, shm_buf + 1024, sector_size);

                for (uint32_t i = 0; i < sector_size; i++)
                    pattern2[i] = (uint8_t)(orig_prev[i] ^ (0xA5u ^ (i * 13u)) ^ 1u);
                memset(shm_buf, 0, shm_bytes);
                memcpy(shm_buf + 512, pattern2, sector_size);

                check(v2_io(ep, BLOCK_V2_OP_WRITE, lba2, 512, 1u, owner_gen,
                            shm, ACCESS_READ, &bytes) == 0 &&
                          bytes == sector_size,
                      "v2 plain SHM bounce write at offset 512");

                memset(shm_buf, 0, shm_bytes);
                check(v2_io(ep, BLOCK_V2_OP_READ, lba2, 1024, 1u, owner_gen,
                            shm, ACCESS_READ | ACCESS_WRITE, &bytes) == 0 &&
                          memcmp(shm_buf + 1024, pattern2, sector_size) == 0,
                      "v2 plain SHM bounce read-back at offset 1024 matches");

                memset(shm_buf, 0, shm_bytes);
                memcpy(shm_buf + 512, orig_prev, sector_size);
                check(v2_io(ep, BLOCK_V2_OP_WRITE, lba2, 512, 1u, owner_gen,
                            shm, ACCESS_READ, &bytes) == 0 &&
                          bytes == sector_size,
                      "v2 plain SHM restore original sector N-2");
                (void)v2_io(ep, BLOCK_V2_OP_FLUSH, 0, 0, 0, owner_gen, -1, 0, 0);

                memset(shm_buf, 0, shm_bytes);
                check(v2_io(ep, BLOCK_V2_OP_READ, lba2, 1024, 1u, owner_gen,
                            shm, ACCESS_READ | ACCESS_WRITE, &bytes) == 0 &&
                          memcmp(shm_buf + 1024, orig_prev, sector_size) == 0,
                      "v2 plain SHM restored sector N-2 matches original");
            }
        }

        /* Bounds & stale owner_gen checks. */
        check(v2_io(ep, BLOCK_V2_OP_READ, sector_count, 0, 1u, owner_gen,
                    shm, ACCESS_READ | ACCESS_WRITE, 0) == -ERANGE,
              "v2 out-of-range LBA rejected with -ERANGE");

        check(v2_io(ep, BLOCK_V2_OP_READ, 0, 0, 1u, owner_gen + 99u,
                    shm, ACCESS_READ | ACCESS_WRITE, 0) == -ENODEV,
              "v2 stale owner_gen rejected with -ENODEV");

        shm_unmap(shm_buf);
    }
    if (shm >= 0)
        close(shm);

    if (!readonly && (flags & BLOCK_V2_FLAG_FLUSH))
        check(v2_io(ep, BLOCK_V2_OP_FLUSH, 0, 0, 0, owner_gen, -1, 0, 0) == 0,
              "v2 FLUSH succeeds");

    check(v2_io(ep, BLOCK_V2_OP_READ, 0, 0, 1u, owner_gen, -1, 0, 0) == -EINVAL,
          "v2 READ without buffer refused with -EINVAL");

    if (owns_ep)
        close(ep);
    printf("blktest: %s (%d failure(s))\n", g_failures ? "FAIL" : "PASS",
           g_failures);
    return g_failures;
}

int main(int argc, char **argv)
{
    int readonly = 1;
    int mode_set = 0;
    const char *target = 0;

    for (int i = 1; i < argc; i++) {
        if (!mode_set && (strcmp(argv[i], "--ro") == 0 ||
                          strcmp(argv[i], "--readonly") == 0 ||
                          strcmp(argv[i], "--rw") == 0)) {
            readonly = strcmp(argv[i], "--rw") != 0;
            mode_set = 1;
        } else if (!target && argv[i][0] != '-') {
            target = argv[i];
        } else {
            printf("usage: blktest [--ro | --rw] [service-name | fd]\n");
            return 1;
        }
    }

    if (target) {
        const int fd = parse_fd(target);
        if (fd >= 0) {
            if (fcntl(fd, F_GETFL, 0) < 0) {
                printf("blktest: no block server on fd %d "
                       "(blksrv is supervised by PID 1)\n", fd);
                return 1;
            }
            return run_v2_test(fd, "fd", 0, readonly);
        }
    }

    const char *svc_name = target ? target : "block";
    char label[80];
    size_t pos = 0;
    static const char prefix[] = "/services/";
    for (size_t i = 0; prefix[i] && pos + 1 < sizeof(label); i++)
        label[pos++] = prefix[i];
    for (size_t i = 0; svc_name[i] && pos + 1 < sizeof(label); i++)
        label[pos++] = svc_name[i];
    label[pos] = '\0';

    const int ep = service_open(svc_name, ACCESS_IPC_CALL);
    if (ep < 0) {
        printf("blktest: cannot open %s (errno %d)\n", label, errno);
        return 1;
    }

    return run_v2_test(ep, label, 1, readonly);
}
