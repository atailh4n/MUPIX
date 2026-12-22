// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stddef.h>
#include <stdint.h>

#include <arch/paging.h>

#include <devfs.h>

#include <kernel/devfs.h>
#include <kernel/errno.h>
#include <kernel/errno_map.h>
#include <kernel/fd.h>
#include <kernel/ipc.h>
#include <kernel/object.h>
#include <kernel/vfs.h>

#include "internal.h"

/*
 * /dev device node registration (task 02 V7): 140 register, 141 unregister.
 *
 * Registration is "create a node in /dev with write+search": there is no
 * separate device capability.  The provider applies the V10 ownership
 * rules; unregistration goes through the VFS unlink path so the sticky
 * rule of /dev (node owner or CAP_FOWNER) is enforced before the provider
 * is asked.
 */

intptr_t sys_dev_register(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    char name[DEVFS_NAME_MAX + 1];
    mupix_dev_sec_t sec;
    object_header_t *ep = NULL;
    vfs_inode_t *dir = NULL;
    cred_t *cred;
    uint32_t type;
    int epfd;
    int rc;

    (void)a4;
    (void)a5;

    if (a0 == 0 || strncpy_from_user(name, (const char *)a0, sizeof(name)) < 0)
        return -EFAULT;
    if (arg_to_fd(a1, &epfd) < 0)
        return -EBADF;
    if (arg_to_u32(a2, &type) < 0)
        return -EINVAL;
    if (a3 == 0 || !paging_user_range_ok(a3, sizeof(sec), false))
        return -EFAULT;
    if (copy_from_user(&sec, (const void *)a3, sizeof(sec)) < 0)
        return -EFAULT;

    rc = fd_get_object_err(epfd, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &ep);
    if (rc < 0)
        return rc;
    if (ep->type != endpoint_object_type())
    {
        object_dereference(ep);
        return -ENODEV;
    }

    cred = cred_current_get();
    if (!cred)
    {
        object_dereference(ep);
        return -ESRCH;
    }

    rc = vfs_lookup("/dev", &dir);
    if (rc == VFS_OK)
    {
        rc = devfs_register(dir, name, ep, type, &sec, cred);
        vfs_inode_dereference(dir);
    }
    else
    {
        rc = errno_from_vfs(rc);
    }

    cred_put(cred);
    object_dereference(ep);
    return rc;
}

intptr_t sys_dev_unregister(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                            uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    char name[DEVFS_NAME_MAX + 1];
    char path[VFS_PATH_MAX];
    size_t pos = 0;
    int rc;

    (void)a1;
    (void)a2;
    (void)a3;
    (void)a4;
    (void)a5;

    if (a0 == 0 || strncpy_from_user(name, (const char *)a0, sizeof(name)) < 0)
        return -EFAULT;
    if (!devfs_name_valid(name))
        return -EINVAL;

    /* "/dev/<name>" */
    {
        static const char prefix[] = "/dev/";

        for (size_t i = 0; prefix[i]; i++)
            path[pos++] = prefix[i];
    }
    for (size_t i = 0; name[i]; i++)
    {
        if (pos + 1 >= sizeof(path))
            return -ENAMETOOLONG;
        path[pos++] = name[i];
    }
    path[pos] = '\0';

    rc = vfs_unlink(path);
    return rc == VFS_OK ? 0 : errno_from_vfs(rc);
}
