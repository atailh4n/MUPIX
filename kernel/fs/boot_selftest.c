// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/boot.h>
#include <kernel/console.h>
#include <kernel/fd.h>
#include <kernel/errno.h>
#include <kernel/task.h>
#include <kernel/vfs.h>
#include <string.h>

/*
 * Boot VFS self-test, shared by every architecture.
 *
 * The initrd data files checked here are produced by the Makefile (the
 * riscv64 initrd rules).  Keep the names and contents in sync with those
 * recipes.  An i386 initrd omits these fixtures. The root listing still
 * has to contain init.
 */
#define SELFTEST_HELLO_FILE   "hello.txt"
#define SELFTEST_HELLO_TEXT   "Hello from the embedded MUPIXFS on riscv64\n"
#define SELFTEST_LONG_FILE    "a-rather-long-file-name-from-the-initrd.txt"
#define SELFTEST_LONG_TEXT    "The long name survives MUPIXFS entry packing.\n"
#define SELFTEST_PATTERN_FILE "pattern.bin"
#define SELFTEST_PATTERN_SIZE 40960u

#define SELFTEST_BUF 256

/*
 * A skipped check is not an error (the file simply is not part of this
 * initrd), but it is not silent either: the caller reports the total once
 * instead of one line per file, so an i386 boot stays quiet.
 */
static uint32_t skipped;

static void skip(const char *path)
{
    (void)path;
    skipped++;
}

/*
 * Read a whole file into @buf (NUL-terminated).  Returns 0 on success,
 * 1 when the file does not exist and -1 on a real read error.
 */
static int read_file(const char *path, char *buf, size_t cap, size_t *out_len)
{
    size_t total = 0;
    int fd = fd_open(path, VFS_O_RDONLY);

    if (fd < 0)
        return fd == -ENOENT ? 1 : -1;

    while (total + 1 < cap)
    {
        size_t done = 0;

        if (fd_read(fd, buf + total, cap - 1 - total, &done) < 0)
        {
            console_puts("[--] vfs self-test: read failed on ");
            console_puts(path);
            console_putc('\n');
            fd_close(fd);
            return -1;
        }
        if (done == 0)
            break;
        total += done;
    }

    fd_close(fd);
    buf[total] = '\0';
    *out_len = total;
    return 0;
}

static int check_compare(const char *path, const char *expect,
                         size_t expect_len)
{
    char buf[SELFTEST_BUF];
    size_t len = 0;
    int rc = read_file(path, buf, sizeof(buf), &len);

    if (rc == 1)
    {
        skip(path);
        return 0;
    }
    if (rc < 0)
        return -1;

    if (len != expect_len || memcmp(buf, expect, expect_len) != 0)
    {
        console_puts("[--] vfs self-test: content mismatch on ");
        console_puts(path);
        console_putc('\n');
        return -1;
    }
    return 0;
}

static int check_stat(const char *path, uint32_t size)
{
    struct mupix_stat st;

    int rc = fd_stat_path(path, &st);
    if (rc < 0 && rc != -ENOENT)
        return -1;
    if (rc == -ENOENT)
    {
        skip(path);
        return 0;
    }

    if (st.size != size)
    {
        console_puts("[--] vfs self-test: bad stat on ");
        console_puts(path);
        console_putc('\n');
        return -1;
    }
    return 0;
}

/*
 * The directory listing must contain every self-test file that exists.
 * init is mandatory. An absent optional fixture is skipped. A file that can
 * be stat'ed but is missing from the listing is a failure.
 */
static int check_readdir_root(void)
{
    static const char *const names[] = {
        BOOT_INIT_FILE,
        SELFTEST_HELLO_FILE,
        SELFTEST_LONG_FILE,
        SELFTEST_PATTERN_FILE,
    };
    int listed[sizeof(names) / sizeof(names[0])] = { 0 };
    char name[VFS_NAME_MAX + 1];
    int fd = fd_open("/", VFS_O_RDONLY);
    int rc = 0;

    if (fd < 0)
    {
        console_puts("[--] vfs self-test: cannot open /\n");
        return -1;
    }

    int next;
    while ((next = fd_readdir(fd, name, sizeof(name))) == 0)
    {
        for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
            if (strcmp(name, names[i]) == 0)
                listed[i] = 1;
    }
    fd_close(fd);
    if (next != -ENOENT)
        return -1;

    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
    {
        struct mupix_stat st;

        if (listed[i])
            continue;

        if (strcmp(names[i], BOOT_INIT_FILE) != 0 && fd_stat_path(names[i], &st) == -ENOENT)
        {
            skip(names[i]);
        }
        else
        {
            console_puts("[--] vfs self-test: readdir / missing ");
            console_puts(names[i]);
            console_putc('\n');
            rc = -1;
        }
    }

    return rc;
}

/*
 * Boot VFS self-check for the initrd root mounted at "/".  External disks
 * are owned and mounted by userspace (blksrv/drv_virtio_blk + fssrv).
 * A failure is reported and boot continues: it must never wedge the kernel.
 */
void vfs_boot_self_test(void)
{
    /* PID 1 has not run yet. The boot process needs its own handle table. */
    if (!task_handle_table())
    {
        console_puts("[--] vfs self-test failed: no boot handle table\n");
        return;
    }
    int ok = 1;

    skipped = 0;

    if (check_compare("/" SELFTEST_HELLO_FILE, SELFTEST_HELLO_TEXT,
                      sizeof(SELFTEST_HELLO_TEXT) - 1) < 0)
        ok = 0;
    if (check_compare("/" SELFTEST_LONG_FILE, SELFTEST_LONG_TEXT,
                      sizeof(SELFTEST_LONG_TEXT) - 1) < 0)
        ok = 0;
    if (check_stat("/" SELFTEST_PATTERN_FILE, SELFTEST_PATTERN_SIZE) < 0)
        ok = 0;
    if (check_readdir_root() < 0)
        ok = 0;

    if (!ok)
    {
        console_puts("[--] vfs self-test failed\n");
    }
    else if (skipped > 0)
    {
        console_puts("[--] vfs self-test: skipped ");
        console_putdec(skipped);
        console_puts(" check(s), test files not present\n");
    }
    else
    {
        console_puts("[OK] vfs self-test\n");
    }
}
