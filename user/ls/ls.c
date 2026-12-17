// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/ls/ls.c - list directories.
 *
 * Output goes to fd 1, so the shell's classic redirection and pipelines
 * (`ls > f`, `ls | cat`) work without any inherited-fd convention.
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

static void err(const char *cmd, const char *path, const char *what)
{
    put(2, cmd);
    put(2, ": ");
    put(2, path);
    put(2, ": ");
    put(2, what);
    put(2, "\n");
}

static int list(const char *path, int out)
{
    struct mupix_stat st;
    char name[256];
    int fd;

    if (stat(path, &st) < 0) {
        err("ls", path, "no such file or directory");
        return 1;
    }
    if (st.type != MUPIX_S_IFDIR) {
        put(out, path);
        put(out, "\n");
        return 0;
    }

    fd = open(path, O_RDONLY);
    if (fd < 0) {
        err("ls", path, "cannot open");
        return 1;
    }
    while (readdir(fd, name, sizeof(name)) == 0) {
        put(out, name);
        put(out, "\n");
    }
    close(fd);
    return 0;
}

int main(int argc, char *argv[])
{
    const int out = 1;
    int status = 0;

    if (argc < 2)
        return list(".", out);
    for (int i = 1; i < argc; i++) {
        if (list(argv[i], out) != 0)
            status = 1;
    }
    return status;
}
