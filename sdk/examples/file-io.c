// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * file-io.c - open/read/write/close on the FAT32 volume mounted at /disk.
 *
 * Exercises the descriptor ABI: open returns an opaque handle, read and
 * write use it, close releases it.  A descriptor is only valid in the
 * process that owns it, so it is never copied into a file or compared to
 * anything but < 0.
 *
 * If /disk is not mounted (no block device) the program reports that and
 * exits 1 instead of faulting.
 */
#include <unistd.h>

static const char path[] = "/disk/sdk-file-io.txt";
static const char payload[] = "written by the MUPIX SDK file-io example\n";

static int write_all(int fd, const char *buf, int len)
{
    int done = 0;

    while (done < len)
    {
        int n = write(fd, buf + done, len - done);

        if (n <= 0)
            return -1;
        done += n;
    }
    return done;
}

int main(void)
{
    char buf[128];
    int fd;
    int n;

    fd = open(path, O_CREAT | O_TRUNC | O_WRONLY);
    if (fd < 0)
    {
        write(1, "file-io: /disk is not available\n", 31);
        return 1;
    }

    if (write_all(fd, payload, (int)(sizeof(payload) - 1)) < 0)
    {
        close(fd);
        return 1;
    }
    close(fd);

    fd = open(path, O_RDONLY);
    if (fd < 0)
        return 1;

    n = read(fd, buf, (int)(sizeof(buf) - 1));
    close(fd);
    if (n <= 0)
        return 1;

    buf[n] = '\0';
    write(1, buf, n);

    /* Leave the volume as we found it. */
    unlink(path);
    return 0;
}
