// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef MUPIX_MOUNT_H
#define MUPIX_MOUNT_H

#include <cred.h>
#include <stdint.h>

/*
 * Mount flags and per-mount security defaults (Auth-A §3.2/§3.4).
 *
 * The flag values are Linux's, so a ported program's MS_* constants mean
 * the same thing on MUPIX.  Only the flags the security model acts on are
 * defined: a mount record carries the whole set, but security_check()
 * only looks at read-only, no-exec and no-suid.
 *
 * MS_RDONLY  a write or attribute change on this mount is -EROFS.
 * MS_NOSUID  exec ignores a file's set-uid/set-gid bits.
 * MS_NODEV   reserved for device-node policy (not checked yet).
 * MS_NOEXEC  exec of a regular file is -EACCES; directory search is not
 *            affected (a directory is not executed).
 */
#define MS_RDONLY 0x0001u
#define MS_NOSUID 0x0002u
#define MS_NODEV  0x0004u
#define MS_NOEXEC 0x0008u
/*
 * MS_BIND attaches an existing tree at another path instead of creating a
 * new filesystem instance.  A bind mount inherits the source's flags and
 * may only add MS_RDONLY / MS_NOEXEC / MS_NOSUID (never remove one).
 */
#define MS_BIND   0x1000u

/*
 * ABI path limit (task 02 V13): every path buffer in the syscall ABI and
 * every path field of a query record is this wide.  A longer path is
 * -ENAMETOOLONG.  The kernel VFS uses the same constant, so records such as
 * MOUNT_LIST have a fixed, architecture-independent size.
 */
#define VFS_PATH_MAX 256

/* Flags of the mount()/umount() syscalls (Linux values). */
#define MNT_FORCE  0x1u
#define MNT_DETACH 0x2u /* detach now, free when the last reference goes */

/* The MS_* bits a mount may carry; everything else is rejected. */
#define MS_VALID_FLAGS (MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC)

/*
 * Userland mount data for a userfs mount (task 02 V5):
 * { ep_handle, volume_id, uid, gid, fmask, dmask }.  The endpoint handle
 * names the filesystem server; fmask/dmask are the FAT-style umask
 * complements (mode = 0777 & ~mask).
 */
typedef struct mount_userfs_data {
    int32_t  ep_handle;
    uint32_t volume_id;
    uint32_t uid;
    uint32_t gid;
    uint16_t fmask;
    uint16_t dmask;
} mount_userfs_data_t;

/*
 * Per-mount security defaults.  A filesystem that stores no metadata
 * (FAT32) synthesizes every object's object_security_t from this record:
 * owner @uid/@gid, @file_mode for regular files and @dir_mode for
 * directories, plus the mount @flags.  The ACL is always empty there.
 *
 * The default FAT32 mount is uid=0 gid=0 fmask=0133 dmask=0022 flags=0,
 * i.e. files 0644 and directories 0755.
 */
typedef struct mount_sec {
    uid_t uid;
    gid_t gid;
    uint16_t file_mode; /* permission bits for regular files */
    uint16_t dir_mode;  /* permission bits for directories */
    uint32_t flags;     /* MS_* */
} mount_sec_t;

/* uid=0 gid=0, files 0644, dirs 0755, no flags (fmask=0133 dmask=0022). */
#define MOUNT_SEC_INITIALIZER \
    { 0u, 0u, 0644u, 0755u, 0u }

/* fmask/dmask are the complement form used by mount options. */
#define MOUNT_MODE_FROM_MASK(mask) ((uint16_t)(0777u & ~(uint16_t)(mask)))

#endif /* MUPIX_MOUNT_H */
