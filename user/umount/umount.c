// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/umount/umount.c - unmount a filesystem (task 02 V4).
 *
 *   umount [-l] <target>
 *
 * -l detaches lazily (MNT_DETACH): the mount leaves the namespace at once
 * and is freed with its last reference.  Needs CAP_MOUNT.
 */
#include <errno.h>
#include <mount.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    int lazy = 0;
    const char *target;

    if (argc >= 2 && (strcmp(argv[1], "-l") == 0 ||
                      strcmp(argv[1], "--lazy") == 0))
    {
        lazy = 1;
        argv++;
        argc--;
    }

    if (argc != 2)
    {
        printf("usage: umount [-l] <target>\n");
        return 2;
    }
    target = argv[1];

    if (umount2(target, lazy ? MNT_DETACH : 0) < 0)
    {
        printf("umount: %s (errno %d)\n", target, errno);
        return 1;
    }
    return 0;
}
