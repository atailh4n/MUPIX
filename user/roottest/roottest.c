// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/roottest/roottest.c - root_switch semantics (task 02 V4).
 *
 * Proves that root_switch():
 *   - re-roots the CALLER (its absolute paths resolve in the new tree),
 *   - resets the caller's cwd only when it no longer resolves,
 *   - leaves another process's open fd and cwd valid in the old tree,
 *   - fails with ENOENT (and changes nothing) for a missing target.
 * Needs CAP_MOUNT.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int g_failures;

static void check(int ok, const char *what)
{
    if (ok)
        printf("PASS: %s\n", what);
    else
        printf("FAIL: %s (errno=%d)\n", what, errno);
    if (!ok)
        g_failures++;
}

int main(void)
{
    int sync_fds[2];
    int sync2_fds[2];
    char c;
    char cwd[128];
    int pid;
    int status = 0;
    int fd;

    printf("roottest: root_switch\n");

    check(mount("initrd", "/oldmnt", "mupixfs", 0, 0) == 0,
          "mount an auxiliary tree at /oldmnt");
    check(mount("initrd", "/.newroot", "mupixfs", 0, 0) == 0,
          "mount the new root at /.newroot");

    if (pipe2(sync_fds, 0) < 0 || pipe2(sync2_fds, 0) < 0)
    {
        printf("roottest: pipe failed\n");
        return 1;
    }

    pid = fork();
    if (pid < 0)
        return 1;
    if (pid == 0)
    {
        /* Child: stay in the old tree across the parent's root_switch. */
        char child_buf[8];

        close(sync_fds[0]);
        close(sync2_fds[1]);
        if (chdir("/oldmnt") < 0)
            return 10;
        fd = open("/oldmnt/roottest", O_RDONLY);
        if (fd < 0)
            return 11;
        c = 'R';
        if (write(sync_fds[1], &c, 1) != 1)
            return 12;
        if (read(sync2_fds[0], &c, 1) != 1)
            return 13;

        if (getcwd(cwd, sizeof(cwd)) == 0 || strcmp(cwd, "/oldmnt") != 0)
            return 14;
        if (read(fd, child_buf, sizeof(child_buf)) <= 0)
            return 15; /* the open fd stays valid in the old tree */
        return 0;
    }

    close(sync_fds[1]);
    close(sync2_fds[0]);
    if (read(sync_fds[0], &c, 1) != 1)
        return 1;

    check(chdir("/oldmnt") == 0, "caller enters /oldmnt");
    check(root_switch("/.newroot") == 0, "root_switch to /.newroot");
    check(getcwd(cwd, sizeof(cwd)) != 0 && strcmp(cwd, "/") == 0,
          "an unresolvable cwd is reset to /");
    check(open("/roottest", O_RDONLY) >= 0,
          "absolute paths resolve in the new root");
    check(open("/oldmnt/roottest", O_RDONLY) < 0 && errno == ENOENT,
          "the old tree's mounts are gone from the new namespace");

    errno = 0;
    check(root_switch("/no-such-root") < 0 && errno == ENOENT,
          "a missing target is ENOENT");
    check(getcwd(cwd, sizeof(cwd)) != 0 && strcmp(cwd, "/") == 0,
          "the root is unchanged after the failure");

    c = 'G';
    (void)write(sync2_fds[1], &c, 1);
    check(waitpid(pid, &status, 0) == pid &&
          WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "the child's cwd and fd stayed valid in the old tree");

    printf("roottest: %s (%d failure(s))\n",
           g_failures ? "FAIL" : "PASS", g_failures);
    return g_failures ? 1 : 0;
}
