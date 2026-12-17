// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/fstest/fstest.c - round-trip test for the user-space filesystem server.
 *
 * Discovers fssrv by name (/services/fs) through libc/include/fsclient.h and
 * checks the served volume against the kernel's own /disk mount (the same
 * FAT32 core, two independent driver stacks: in-kernel ATA/virtio versus
 * blksrv + fssrv in ring 3).
 *
 * The FAT32 images used by the QEMU runner carry the same hello.txt on both
 * disks, so the two reads compare the same file contents through both
 * paths.  All other checks run only through the server: create, write,
 * read back, stat/fstat, readdir, truncate, seek/write past EOF, error
 * cases and unlink.
 *
 * Prints PASS/FAIL per check; the exit status is the number of failures.
 */
#include <errno.h>
#include <fcntl.h>
#include <fsclient.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int g_failures;

static int check(int ok, const char *what)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        g_failures++;
    return ok;
}

/* Read a whole small file through the fs server.  Returns bytes or -1. */
static int read_server(const char *path, char *buf, int cap)
{
    int fd = fs_open(path, O_RDONLY);
    int n;

    if (fd < 0)
        return -1;
    n = fs_read(fd, buf, (uint32_t)cap);
    fs_close(fd);
    return n;
}

static void test_hello(void)
{
    char served[128];
    char kernel_buf[128];
    int n_served;
    int n_kernel = -1;
    int fd;

    n_served = read_server("/hello.txt", served, (int)sizeof(served) - 1);
    if (n_served < 0)
    {
        check(0, "hello.txt: open/read through the fs server");
        return;
    }
    served[n_served] = '\0';

    fd = open("/disk/hello.txt", O_RDONLY);
    if (fd >= 0)
    {
        n_kernel = read(fd, kernel_buf, (int)sizeof(kernel_buf) - 1);
        close(fd);
    }
    if (n_kernel < 0)
    {
        printf("fstest: /disk/hello.txt not readable (errno %d): the kernel "
               "mount must still work\n", errno);
        check(0, "hello.txt: kernel /disk read");
        return;
    }
    kernel_buf[n_kernel] = '\0';

    check(n_served == n_kernel && memcmp(served, kernel_buf, (size_t)n_served) == 0,
          "hello.txt: fs server matches the kernel /disk mount");
    if (n_served != n_kernel || memcmp(served, kernel_buf, (size_t)n_served) != 0)
        printf("fstest: server %d bytes, kernel %d bytes\n", n_served, n_kernel);
}

static void test_file_ops(void)
{
    static const char payload[] = "0123456789";
    char buf[64];
    fs_stat_t st;
    fs_dirent_t de;
    int fd;
    int n;

    /* --- create, write, read back ---------------------------------- */
    fd = fs_open("/newdir/f.txt", O_CREAT | O_RDWR);
    if (!check(fd >= 0, "create /newdir/f.txt (O_CREAT)"))
        return;

    check(fs_write(fd, payload, sizeof(payload) - 1) ==
              (int)(sizeof(payload) - 1),
          "write 10 bytes");
    check(fs_close(fd) == 0, "close after write");

    /* --- sequential read, then past EOF ---------------------------- */
    fd = fs_open("/newdir/f.txt", O_RDONLY);
    if (!check(fd >= 0, "re-open /newdir/f.txt for read"))
        return;

    memset(buf, 0, sizeof(buf));
    n = fs_read(fd, buf, 4);
    check(n == 4 && memcmp(buf, "0123", 4) == 0, "read first 4 bytes");

    memset(buf, 0, sizeof(buf));
    n = fs_read(fd, buf, 100);
    check(n == 6 && memcmp(buf, "456789", 6) == 0, "read the remaining 6");

    n = fs_read(fd, buf, 100);
    check(n == 0, "read past EOF returns 0");

    check(fs_fstat(fd, &st) == 0 && st.size == 10 && st.type == FS_S_IFREG,
          "fstat: size 10, regular file");
    check(fs_close(fd) == 0, "close after read");

    /* --- path stat ------------------------------------------------- */
    check(fs_stat("/newdir/f.txt", &st) == 0 && st.size == 10 &&
              st.type == FS_S_IFREG,
          "stat /newdir/f.txt: size 10");

    /* --- readdir --------------------------------------------------- */
    fd = fs_open("/newdir", O_RDONLY);
    if (check(fd >= 0, "open /newdir for readdir"))
    {
        check(fs_readdir(fd, &de) == 0 && strcmp(de.name, "f.txt") == 0,
              "readdir /newdir lists f.txt");
        check(fs_readdir(fd, &de) < 0 && errno == ENOENT,
              "readdir ends with ENOENT");
        fs_close(fd);
    }

    /* --- lseek past EOF, write extends with zeros ------------------- */
    fd = fs_open("/newdir/f.txt", O_RDWR);
    if (check(fd >= 0, "open /newdir/f.txt for seek/write"))
    {
        check(fs_lseek(fd, 15, SEEK_SET) == 15, "lseek to 15");
        check(fs_write(fd, "X", 1) == 1, "write one byte past EOF");

        check(fs_fstat(fd, &st) == 0 && st.size == 16,
              "write past EOF extends the size to 16");

        check(fs_lseek(fd, 10, SEEK_SET) == 10, "lseek back to 10");
        memset(buf, 0xAA, sizeof(buf));
        n = fs_read(fd, buf, 6);
        check(n == 6 && buf[0] == 0 && buf[4] == 0 && buf[5] == 'X',
              "the hole reads as zeros and X sits at 15");
        fs_close(fd);
    }

    /* --- truncate -------------------------------------------------- */
    check(fs_truncate("/newdir/f.txt") == 0, "truncate /newdir/f.txt");
    check(fs_stat("/newdir/f.txt", &st) == 0 && st.size == 0,
          "stat after truncate: size 0");

    /* --- error cases ----------------------------------------------- */
    check(fs_mkdir("/newdir") < 0 && errno == EEXIST,
          "mkdir existing name fails with EEXIST");
    check(fs_mkdir("/missing/x") < 0 && errno == ENOENT,
          "mkdir under a missing parent fails with ENOENT");
    check(fs_open("/newdir/f.txt/x", O_RDONLY) < 0 && errno == ENOTDIR,
          "open below a regular file fails with ENOTDIR");

    /* --- unlink ---------------------------------------------------- */
    check(fs_unlink("/newdir/f.txt") == 0, "unlink /newdir/f.txt");
    fd = fs_open("/newdir", O_RDONLY);
    if (fd >= 0)
    {
        check(fs_readdir(fd, &de) < 0 && errno == ENOENT,
              "readdir /newdir is empty after unlink");
        fs_close(fd);
    }
}

int main(void)
{
    printf("fstest: filesystem-server round trip\n");

    if (!fs_available())
    {
        printf("fstest: no filesystem service (/services/fs, errno %d; "
               "fssrv is started by the shell at boot)\n", errno);
        return 1;
    }

    test_hello();

    if (fs_mkdir("/newdir") < 0)
    {
        printf("fstest: cannot create /newdir (errno %d)\n", errno);
        g_failures++;
    }
    else
    {
        check(1, "mkdir /newdir");
        test_file_ops();
    }

    printf("fstest: %s (%d failure(s))\n", g_failures ? "FAIL" : "PASS",
           g_failures);
    return g_failures;
}
