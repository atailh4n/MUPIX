// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/cat/cat.c - concatenate files.
 *
 * Output is fd 1 and, with no operands, input is fd 0: the shell's classic
 * redirection (`cat < f`, `cat f > g`, `cat | ...`) just works.  A regular
 * file is read up to its fstat() size so that `cat f >> f` terminates
 * instead of chasing its own appends.
 */
#include <unistd.h>
#include <fcntl.h>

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

static void err(const char *path, const char *what)
{
    put(2, "cat: ");
    if (path) {
        put(2, path);
        put(2, ": ");
    }
    put(2, what);
    put(2, "\n");
}

/* Copy fd to out.  limit < 0 means "until EOF". */
static int copy(int fd, int out, int limit)
{
    char buf[512];
    int total = 0;

    for (;;) {
        int want = sizeof(buf);
        int n;

        if (limit >= 0 && total + want > limit)
            want = limit - total;
        if (want <= 0)
            return 0;

        n = read(fd, buf, want);
        if (n < 0) {
            err(0, "read error");
            return 1;
        }
        if (n == 0)
            return 0;

        {
            int off = 0;

            while (off < n) {
                int w = write(out, buf + off, n - off);

                if (w <= 0) {
                    err(0, "write error");
                    return 1;
                }
                off += w;
            }
        }
        total += n;
    }
}

int main(int argc, char *argv[])
{
    const int out = 1;
    int status = 0;

    if (argc < 2)
        return copy(0, out, -1);

    for (int i = 1; i < argc; i++) {
        struct mupix_stat st;
        int limit = -1;
        int fd = open(argv[i], O_RDONLY);

        if (fd < 0) {
            err(argv[i], "no such file or directory");
            status = 1;
            continue;
        }
        if (fstat(fd, &st) == 0 && st.type == MUPIX_S_IFREG)
            limit = (int)st.size;
        if (copy(fd, out, limit) != 0)
            status = 1;
        close(fd);
    }
    return status;
}
