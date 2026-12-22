// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_DEVFS_H
#define KERNEL_DEVFS_H

#include <stddef.h>
#include <stdint.h>

#include <cred.h>
#include <devfs.h>

#include <kernel/vfs.h>

/**
 * /dev device filesystem (task 02 V7).
 *
 * A VFS provider: the root directory holds the built-in kernel nodes
 * (null, zero, full, random, urandom, console) plus dynamic nodes a
 * service publishes with SYS_DEV_REGISTER.  Each dynamic node forwards
 * its operations to the endpoint the registering service passed.
 *
 * Identity
 * --------
 * Every node has a unique st_ino (per mount) and st_rdev.  Built-in nodes
 * use a fixed major/minor; dynamic nodes get a monotonically increasing
 * minor under DEVFS_MAJOR_DYNAMIC.  st_dev (the mount id) distinguishes
 * two /dev mounts.
 *
 * Rules
 * -----
 * - /dev is a sticky directory (V10): deleting a name needs its owner or
 *   CAP_FOWNER, and the VFS enforces that before reaching the provider.
 * - Built-in nodes cannot be removed (-EPERM).
 * - Registration needs write+search on /dev; a uid outside the caller's
 *   effective uid needs CAP_CHOWN, a gid outside its effective and
 *   supplementary groups needs CAP_CHOWN.
 */

/* Longest node name, [a-z0-9_-] only. */
#define DEVFS_NAME_MAX 31

/* 1 when @name is a valid node name: 1..31 chars of [a-z0-9_-]. */
int devfs_name_valid(const char *name);

/* Device number layout: major in the high 16 bits, minor in the low. */
#define DEVFS_MAJOR_BUILTIN 1u
#define DEVFS_MAJOR_DYNAMIC 2u
#define DEVFS_RDEV(major, minor) \
    ((((uint32_t)(major)) << 16) | ((uint32_t)(minor) & 0xFFFFu))

/* The /dev provider type, mounted by the kernel at boot. */
extern const vfs_fs_type_t devfs_fs_type;

struct object_header;

/**
 * devfs_mount - Mount a fresh /dev instance at @target
 *
 * @target must normalize to exactly "/dev" (-EINVAL otherwise).  The root
 * directory is owned by @uid/@gid (boot passes 0 and the terminal class
 * group) with mode 01775.  Requires CAP_MOUNT at the syscall layer.
 */
int devfs_mount(const char *target, uid_t uid, gid_t gid, uint16_t mode,
                uint32_t flags);

/**
 * devfs_register - Publish dynamic node @name backed by endpoint @ep
 *
 * @dir must be the root of a devfs mount, @ep an endpoint object the
 * caller keeps a reference to (the node takes its own reference).
 * Applies the V10 rules to @sec and @c.  Returns 0 or a negative errno.
 */
int devfs_register(vfs_inode_t *dir, const char *name,
                   struct object_header *ep, uint32_t kind,
                   const mupix_dev_sec_t *sec, const cred_t *c);

/**
 * devfs_unregister - Retire dynamic node @name
 *
 * The provider-level half of the sticky rule: the node owner or
 * CAP_FOWNER.  Built-in nodes are -EPERM.  The VFS unlink path applies
 * the directory sticky check before this is reached.
 */
int devfs_unregister(vfs_inode_t *dir, const char *name, const cred_t *c);

#endif /* KERNEL_DEVFS_H */
