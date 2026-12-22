// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/historytest/historytest.c - guest history persistence test (H3).
 *
 * Runs the real user/shell/history.c against the real filesystem:
 *
 *   restart  save in one process image, forget everything, load again -
 *            the records must come back (a shell restarted by init).
 *   two      two forked "shells" load, add and save at the same time;
 *            O_APPEND must keep both records, neither may clobber the
 *            other.
 *
 * The directory is argv[1], else /disk, else /.  With no writable
 * filesystem (a diskless boot on the read-only initrd) the test reports
 * SKIP instead of a false failure, so it is safe to run anywhere.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "history.h"

static int g_failed;

static void check(int ok, const char *what)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        g_failed++;
}

static int join_path(char *buf, int cap, const char *dir, const char *name)
{
    int n = 0;

    for (int i = 0; dir && dir[i] && n < cap - 1; i++)
        buf[n++] = dir[i];
    if (n > 0 && buf[n - 1] != '/' && n < cap - 1)
        buf[n++] = '/';
    for (int i = 0; name[i] && n < cap - 1; i++)
        buf[n++] = name[i];
    buf[n] = '\0';
    return n < cap ? 0 : -1;
}

/* Can @dir hold a plain file?  Leave nothing behind. */
static int dir_writable(const char *dir)
{
    char path[256];
    int fd;

    if (join_path(path, sizeof path, dir, ".mupix_history_probe") < 0)
        return 0;
    fd = openat(AT_FDCWD, path, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd < 0)
        return 0;
    close(fd);
    (void)unlink(path);
    return 1;
}

/* A fresh load in a new process image sees the saved records. */
static void test_restart(const char *path)
{
    (void)unlink(path);
    history_clear();
    check(history_load(path) == 0, "restart: load an empty history");
    check(history_add("echo first") == 1, "restart: add first");
    check(history_add("echo second") == 1, "restart: add second");
    check(history_save() == 0, "restart: save");

    /* "Shell restart": the next image starts with no memory. */
    history_clear();
    check(history_load(path) == 0, "restart: reload");
    check(history_count() == 2, "restart: both records survived");
    check(strcmp(history_get(1), "echo first") == 0,
          "restart: oldest record in order");
    check(strcmp(history_get(0), "echo second") == 0,
          "restart: newest record in order");
}

/* Two processes appending to the same file keep both records. */
static void test_two_shells(const char *path)
{
    const char *one = "echo from-shell-one";
    const char *two = "echo from-shell-two";
    int pid[2];
    int st;

    (void)unlink(path);
    history_clear();
    (void)history_load(path);

    for (int i = 0; i < 2; i++)
    {
        pid[i] = fork();
        if (pid[i] == 0)
        {
            /* Each child is a separate shell with its own memory. */
            history_clear();
            if (history_load(path) != 0)
                exit(2);
            history_add(i == 0 ? one : two);
            exit(history_save() == 0 ? 0 : 1);
        }
        if (pid[i] < 0)
        {
            check(0, "two: fork");
            return;
        }
    }
    for (int i = 0; i < 2; i++)
    {
        st = 0;
        if (waitpid(pid[i], &st, 0) != pid[i] || st != 0)
        {
            check(0, "two: a shell failed to save");
            return;
        }
    }

    history_clear();
    check(history_load(path) == 0, "two: reload after both shells");
    check(history_count() == 2, "two: both records are present");
    {
        int seen_one = 0;
        int seen_two = 0;

        for (int i = 0; i < history_count(); i++)
        {
            seen_one |= strcmp(history_get(i), one) == 0;
            seen_two |= strcmp(history_get(i), two) == 0;
        }
        check(seen_one, "two: shell one's record survived");
        check(seen_two, "two: shell two's record survived");
    }
}

int main(int argc, char **argv)
{
    char path[256];
    const char *dir = argc > 1 ? argv[1] : 0;

    printf("historytest: persistent history\n");

    if (!dir)
        dir = dir_writable("/disk") ? "/disk"
             : dir_writable("/")  ? "/"
                                  : 0;
    else if (!dir_writable(dir))
        dir = 0;
    if (!dir)
    {
        printf("historytest: SKIP (no writable filesystem)\n");
        return 0;
    }
    if (join_path(path, sizeof path, dir, ".mupix_history_test") < 0)
    {
        printf("historytest: SKIP (path too long)\n");
        return 0;
    }

    test_restart(path);
    test_two_shells(path);

    (void)unlink(path);
    history_clear();

    if (g_failed == 0)
    {
        printf("HISTORYTEST RESULT: PASS\n");
        return 0;
    }
    printf("HISTORYTEST RESULT: FAIL (%d)\n", g_failed);
    return 1;
}
