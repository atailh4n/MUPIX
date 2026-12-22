// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/mounttest/mounttest.c - mount flag matrix (task 02 V3/V4).
 *
 * Mounts the initrd at private paths and checks MS_RDONLY, MS_NOEXEC, bind
 * inheritance/narrowing, EBUSY and MNT_DETACH.  Needs CAP_MOUNT.
 */
#include <errno.h>
#include <fcntl.h>
#include <mount.h>
#include <query.h>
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

static uint32_t mount_flags_of(const char *target)
{
    _Alignas(8) uint8_t buf[sizeof(query_list_hdr_t) +
            16 * sizeof(query_mount_info_t)];
    query_list_hdr_t hdr;
    const query_mount_info_t *recs;

    memset(&hdr, 0, sizeof(hdr));
    memcpy(buf, &hdr, sizeof(hdr));
    if (sys_query(SYS_QUERY_ALL, QUERY_MOUNT_LIST, buf, sizeof(buf)) < 0)
        return 0xFFFFFFFFu;
    memcpy(&hdr, buf, sizeof(hdr));
    recs = (const query_mount_info_t *)(buf + sizeof(hdr));
    for (uint32_t i = 0; i < hdr.count; i++)
        if (strcmp(recs[i].target, target) == 0)
            return recs[i].flags;
    return 0xFFFFFFFFu;
}

int main(void)
{
    char buf[8];
    int fd;

    printf("mounttest: mount flag matrix\n");

    check(mount("initrd", "/mt", "mupixfs", 0, 0) == 0, "mount at /mt");
    check(mount("initrd", "/mtro", "mupixfs", MS_RDONLY, 0) == 0,
          "mount at /mtro read-only");
    check(mount("initrd", "/mtnx", "mupixfs", MS_NOEXEC, 0) == 0,
          "mount at /mtnx noexec");

    errno = 0;
    fd = open("/mtro/init", O_WRONLY);
    check(fd < 0 && errno == EROFS, "a write open on MS_RDONLY is EROFS");
    if (fd >= 0)
        close(fd);

    fd = open("/mt/init", O_RDONLY);
    check(fd >= 0, "the unrestricted mount is readable");
    if (fd >= 0)
        close(fd);

    check(mount_flags_of("/mtnx") == MS_NOEXEC,
          "MOUNT_LIST reports the noexec mount");

    check(mount("initrd", "/mtb", "mupixfs", 0, 0) == 0,
          "mount a bind source at /mtb");
    check(mount("/mtb", "/mtb-ro", 0, MS_BIND | MS_RDONLY, 0) == 0,
          "bind /mtb read-only");
    check(mount_flags_of("/mtb-ro") == MS_RDONLY,
          "the bind mount carries the added flag");
    check(mount("/mtb-ro", "/mtb-nx", 0, MS_BIND | MS_NOEXEC, 0) == 0,
          "bind of a bind adds noexec");
    check(mount_flags_of("/mtb-nx") == (MS_RDONLY | MS_NOEXEC),
          "inherited and added flags combine");
    check(mount("/mtb", "/mtb-bad", 0, MS_BIND | MS_NODEV, 0) < 0 &&
          errno == EINVAL, "MS_NODEV cannot be added by a bind");

    fd = open("/mt/init", O_RDONLY);
    check(fd >= 0, "open a file to make the mount busy");
    check(umount("/mt") < 0 && errno == EBUSY,
          "umount is EBUSY with an open file");
    if (fd >= 0)
        close(fd);
    check(umount("/mt") == 0, "umount succeeds after the close");

    check(mount("initrd", "/mtd", "mupixfs", 0, 0) == 0,
          "mount at /mtd for detach");
    fd = open("/mtd/init", O_RDONLY);
    check(fd >= 0, "open a file on /mtd");
    check(umount2("/mtd", MNT_DETACH) == 0, "MNT_DETACH unlinks immediately");
    check(fd >= 0 && read(fd, buf, sizeof(buf)) > 0,
          "the open file still works after detach");
    if (fd >= 0)
        close(fd);
    check(open("/mtd/init", O_RDONLY) < 0 && errno == ENOENT,
          "a new path does not reach the detached mount");

    check(umount("/mtb-nx") == 0, "umount /mtb-nx");
    check(umount("/mtb-ro") == 0, "umount /mtb-ro");
    check(umount("/mtb") == 0, "umount /mtb");
    check(umount("/mtnx") == 0, "umount /mtnx");
    check(umount("/mtro") == 0, "umount /mtro");

    printf("mounttest: %s (%d failure(s))\n",
           g_failures ? "FAIL" : "PASS", g_failures);
    return g_failures ? 1 : 0;
}
