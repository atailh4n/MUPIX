// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * fileio.c - open/read/close through the MUPIX VFS.
 *
 * The path argument is resolved by the kernel (MUPIX openat with
 * AT_FDCWD), so this works for a file in the initrd (/hello.txt) or on
 * the FAT32 disk (/disk/...).  Defaults to hello.txt in the cwd.
 */
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "hello.txt";
    char buf[256];
    int fd, n;

    fd = open(path, O_RDONLY);
    if (fd < 0)
    {
        perror(path);
        return 1;
    }

    printf("fileio: %s (fd %d)\n", path, fd);
    while ((n = read(fd, buf, sizeof(buf))) > 0)
        write(1, buf, (size_t)n);
    if (n < 0)
    {
        perror("read");
        close(fd);
        return 1;
    }
    close(fd);
    return 0;
}
