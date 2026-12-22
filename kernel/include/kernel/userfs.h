// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_USERFS_H
#define KERNEL_USERFS_H

#include <stdint.h>

/**
 * userfs - a filesystem provider backed by a user-space filesystem server
 * (task 02 V5, kernel/fs/userfs.c).
 *
 * The server is an IPC endpoint held by the mount.  Every VFS provider
 * operation becomes one synchronous IPC call carrying a request page; the
 * page is a MUPIX shared-memory object the kernel creates per request and
 * transfers to the server.  The server replies with a status and writes any
 * result payload back into the same page.
 *
 * If the server dies (its endpoint is destroyed / the peer process exits),
 * the mount is marked dead: every later operation returns -EIO, existing
 * open handles fail the same way, and new opens are refused with -ENODEV.
 * The mount can still be unmounted.
 */

/*
 * Mount a userfs instance at @target from the mount_userfs_data_t @data of
 * the caller.  Requires CAP_MOUNT (checked by the syscall layer).  The
 * endpoint handle is resolved in the caller's descriptor table and kept for
 * the lifetime of the mount.
 *
 * Returns 0 or a negative errno (-ENODEV for a dead endpoint, -EBADF for a
 * bad handle, -EINVAL for bad data, -ENOMEM, ...).
 */
int userfs_mount(const char *target, uint32_t flags, const void *data);

#endif /* KERNEL_USERFS_H */
