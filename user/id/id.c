// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/id/id.c - report the process credentials.
 *
 * Prints "uid=N gid=N" for the effective user and group id (syscalls 23
 * and 24, wrapped as getuid()/getgid() in libc/src/unistd.c).  MUPIX has
 * a single uid/gid per task - no real/effective split and no
 * supplementary group list yet - so this is the whole identity.
 *
 * Output goes to fd 1, so redirection and pipelines work like any other
 * program.
 */
#include <unistd.h>

static void put(int fd, const char *s)
{
    int n = 0;

    while (s[n])
        n++;
    while (n > 0) {
        int w = write(fd, s, n);

        if (w <= 0)
            break;
        s += w;
        n -= w;
    }
}

static void put_uint(int fd, unsigned int v)
{
    char buf[12];
    int i = 0;

    do {
        buf[i++] = (char)('0' + v % 10);
        v /= 10;
    } while (v > 0);

    while (i > 0)
        write(fd, &buf[--i], 1);
}

int main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    put(1, "uid=");
    put_uint(1, (unsigned int)getuid());
    put(1, " gid=");
    put_uint(1, (unsigned int)getgid());
    put(1, "\n");
    return 0;
}
