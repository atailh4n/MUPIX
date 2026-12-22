// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/fsynctest/fsynctest.c - shutdown filesystem primitives
 * (plan 0.10-03 B6c, §3.8 / B21).
 *
 *   fsynctest [block-device] [partition]
 *
 * Runs against a volume that is NOT mounted in the kernel namespace (the
 * test boot starts fssrv with --no-mount), so unmounting it disturbs no
 * other service.  It checks:
 *   - FS_OP_SYNC succeeds and reaches the block flush acknowledgement,
 *   - FS_OP_UNMOUNT with open handles returns -EBUSY plus the handle count
 *     and already refuses new OPENs,
 *   - after the handles drain UNMOUNT detaches the volume and OPEN returns
 *     -ENODEV,
 *   - reopening the volume finds the file data, the FAT chain and the
 *     directory entry intact.
 *
 * The final line is "fsynctest: PASS" or "fsynctest: FAIL (n)".
 */
#include <errno.h>
#include <fcntl.h>
#include <fs_ipc.h>
#include <fsclient.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define TEST_PATTERN_LEN 3000

static int g_failures;
static uint8_t g_pattern[TEST_PATTERN_LEN];

static void check(int cond, const char *what)
{
    if (!cond)
    {
        printf("fsynctest: FAIL: %s (errno %d)\n", what, errno);
        g_failures++;
    }
}

static void fill_pattern(void)
{
    for (int i = 0; i < TEST_PATTERN_LEN; i++)
        g_pattern[i] = (uint8_t)('A' + (i * 7 + i / 26) % 26);
}

static uint32_t parse_u32(const char *s)
{
    uint32_t v = 0;

    while (s && *s >= '0' && *s <= '9')
        v = v * 10u + (uint32_t)(*s++ - '0');
    return v;
}

int main(int argc, char **argv)
{
    const char *dev = argc > 1 ? argv[1] : "block";
    const uint32_t partition = argc > 2 ? parse_u32(argv[2]) : 0;

    fill_pattern();

    const int ep = service_open("fs", ACCESS_IPC_CALL);
    if (ep < 0)
    {
        printf("fsynctest: FAIL: cannot open /services/fs\n");
        return 1;
    }

    fs_client_t c;
    if (fs_client_init(&c, ep) < 0)
    {
        printf("fsynctest: FAIL: fs_client_init (errno %d)\n", errno);
        return 1;
    }

    uint32_t vid = 0;
    if (fs_client_open_volume(&c, dev, partition, 0, 0, 0133, 0022, 0,
                              &vid) < 0)
    {
        printf("fsynctest: FAIL: open volume %s/%u (errno %d)\n", dev,
               (unsigned)partition, errno);
        fs_client_destroy(&c);
        return 1;
    }
    /* Pin every path operation of this client to the test volume. */
    c.vol_gen = vid;
    printf("fsynctest: volume %s/%u id=%u\n", dev, (unsigned)partition,
           (unsigned)vid);

    check(fs_client_mkdir(&c, "/SYNCT") == 0, "create directory");
    const int fd = fs_client_open(&c, "/SYNCT/DATA.TXT",
                                  O_CREAT | O_RDWR);
    check(fd >= 0, "create data file");
    if (fd >= 0)
        check(fs_client_write(&c, fd, g_pattern, sizeof(g_pattern)) ==
                  (int)sizeof(g_pattern),
              "write data across clusters");

    /* Dirty data + FAT + directory entry are on the block transport now;
     * SYNC must wait for its flush acknowledgement. */
    check(fs_client_sync_volume(&c, vid) == 0, "volume SYNC succeeds");

    uint32_t handles = 0;
    check(fs_client_unmount(&c, vid, &handles) < 0 && errno == EBUSY,
          "UNMOUNT with an open handle is -EBUSY");
    check(handles >= 1, "UNMOUNT reports the open handle count");
    printf("fsynctest: UNMOUNT busy with %u handle(s)\n", (unsigned)handles);

    check(fs_client_open(&c, "/SYNCT/LATE.TXT", O_CREAT | O_RDWR) < 0 &&
              errno == ENODEV,
          "OPEN refused while the unmount is pending");

    check(fs_client_close(&c, fd) == 0, "close the data handle");
    handles = 1;
    check(fs_client_unmount(&c, vid, &handles) == 0, "UNMOUNT succeeds");
    check(handles == 0, "successful UNMOUNT reports no handles");

    check(fs_client_open(&c, "/SYNCT/DATA.TXT", O_RDONLY) < 0 &&
              errno == ENODEV,
          "OPEN after UNMOUNT is -ENODEV");

    /* Reopen the same volume: data, FAT chain and directory entry survive. */
    uint32_t vid2 = 0;
    check(fs_client_open_volume(&c, dev, partition, 0, 0, 0133, 0022, 0,
                                &vid2) == 0,
          "reopen the volume");
    check(vid2 != vid, "reopen returns a fresh volume id");
    c.vol_gen = vid2;

    const int rfd = fs_client_open(&c, "/SYNCT/DATA.TXT", O_RDONLY);
    check(rfd >= 0, "open the data file after remount");
    if (rfd >= 0)
    {
        uint8_t back[TEST_PATTERN_LEN];
        const int n = fs_client_read(&c, rfd, back, sizeof(back));
        check(n == (int)sizeof(back), "read the whole file after remount");
        check(n == (int)sizeof(back) &&
                  memcmp(back, g_pattern, sizeof(back)) == 0,
              "file data persisted across unmount/remount");
        check(fs_client_close(&c, rfd) == 0, "close the read handle");
    }

    const int dfd = fs_client_open(&c, "/SYNCT", O_RDONLY);
    check(dfd >= 0, "open the directory after remount");
    if (dfd >= 0)
    {
        fs_dirent_t de;
        int found = 0;
        for (int i = 0; i < 8 && fs_client_readdir(&c, dfd, &de) == 0; i++)
        {
            if (strcmp(de.name, "DATA.TXT") == 0)
                found = 1;
        }
        check(found, "directory entry persisted across unmount/remount");
        check(fs_client_close(&c, dfd) == 0, "close the directory handle");
    }

    (void)fs_client_close_volume(&c, vid2);
    fs_client_destroy(&c);

    if (g_failures)
    {
        printf("fsynctest: FAIL (%d)\n", g_failures);
        return 1;
    }
    printf("fsynctest: PASS\n");
    return 0;
}
