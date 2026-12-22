// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <mount.h>
#include <cred.h>
#include <mupix_ids.h>

#include <kernel/devfs.h>
#include <kernel/errno.h>
#include <kernel/errno_map.h>
#include <kernel/mupixfs_vfs.h>
#include <kernel/userfs.h>
#include <kernel/vfs.h>

#include "internal.h"

/*
 * Mount namespace syscalls (task 02 V4): mount, umount, root_switch.
 *
 * Authority is the single CAP_MOUNT capability (Auth-A numbering, bit 9);
 * without it every call is -EPERM before any argument is touched.  The
 * VFS owns the tree rules (MS_* flags, bind inheritance, detach
 * semantics); this layer only validates and copies the user arguments.
 */

static int mount_cap_check(void)
{
    cred_t *cred = cred_current_get();
    int ok;

    if (!cred)
        return -ESRCH;
    ok = cred_has_cap(cred, CAP_MOUNT);
    cred_put(cred);
    return ok ? 0 : -EPERM;
}

static int copy_path_arg(const char *uarg, char *out, size_t cap)
{
    if (!uarg)
        return -EFAULT;
    return strncpy_from_user(out, uarg, cap) < 0 ? -EFAULT : 0;
}

/* Resolve a user path against the caller's cwd/root into @out. */
static int resolve_user_path(const char *uarg, char *out, size_t cap)
{
    char raw[256];
    int rc;

    if (!uarg)
        return -EFAULT;
    if (strncpy_from_user(raw, uarg, sizeof(raw)) < 0)
        return -EFAULT;
    rc = vfs_path_from_cwd(raw, out, cap);
    return rc == VFS_OK ? 0 : errno_from_vfs(rc);
}

static intptr_t sys_mount_common(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                 uintptr_t a3, uintptr_t a4)
{
    const char *source_u = (const char *)a0;
    const char *target_u = (const char *)a1;
    const char *fstype_u = (const char *)a2;
    const uint32_t flags = (uint32_t)a3;
    const void *data_u = (const void *)a4;
    char source[VFS_PATH_MAX];
    char fstype[16];
    char target[VFS_PATH_MAX];
    char source_resolved[VFS_PATH_MAX];
    cred_t *cred;
    mount_sec_t sec;
    int rc;

    rc = mount_cap_check();
    if (rc < 0)
        return rc;

    if ((flags & ~(uint32_t)(MS_VALID_FLAGS | MS_BIND)) != 0)
        return -EINVAL;

    rc = copy_path_arg(target_u, target, sizeof(target));
    if (rc < 0)
        return rc;
    rc = resolve_user_path(target_u, target, sizeof(target));
    if (rc < 0)
        return rc;

    if (flags & MS_BIND)
    {
        rc = resolve_user_path(source_u, source_resolved,
                               sizeof(source_resolved));
        if (rc < 0)
            return rc;
        return errno_from_vfs(
            vfs_mount_bind(target, source_resolved, flags));
    }

    if (fstype_u)
    {
        rc = copy_path_arg(fstype_u, fstype, sizeof(fstype));
        if (rc < 0)
            return rc;
    }
    else
    {
        fstype[0] = '\0';
    }

    if (source_u)
    {
        rc = copy_path_arg(source_u, source, sizeof(source));
        if (rc < 0)
            return rc;
    }
    else
    {
        source[0] = '\0';
    }

    cred = cred_current_get();
    if (!cred)
        return -ESRCH;
    memset(&sec, 0, sizeof(sec));
    sec.uid = cred->euid;
    sec.gid = cred->egid;
    sec.file_mode = 0644u;
    sec.dir_mode = 0755u;
    sec.flags = flags & MS_VALID_FLAGS;
    cred_put(cred);

    if (strcmp(fstype, "mupixfs") == 0)
    {
        rc = vfs_mount_full(target, &mupixfs_fs_type, NULL, &sec,
                            source[0] ? source : "initrd");
        return errno_from_vfs(rc);
    }
    if (strcmp(fstype, "userfs") == 0)
        return userfs_mount(target, flags, data_u);
    if (strcmp(fstype, "dev") == 0)
    {
        /*
         * The device filesystem has exactly one home: /dev.  Its root
         * descriptor (sticky, terminal class group) is set by the mount
         * helper; a second /dev mount elsewhere would give device nodes a
         * second namespace.
         */
        if (strcmp(target, "/dev") != 0)
            return -EINVAL;
        return devfs_mount(target, 0, MUPIX_GID_TTY, 01775u,
                           flags & MS_VALID_FLAGS);
    }
    return -ENODEV;
}

intptr_t sys_mount(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a5;
    return sys_mount_common(a0, a1, a2, a3, a4);
}

intptr_t sys_umount(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    char target[VFS_PATH_MAX];
    uint32_t flags;
    int rc;

    (void)a2; (void)a3; (void)a4; (void)a5;

    rc = mount_cap_check();
    if (rc < 0)
        return rc;
    if (arg_to_u32(a1, &flags) < 0)
        return -EINVAL;
    rc = resolve_user_path((const char *)a0, target, sizeof(target));
    if (rc < 0)
        return rc;
    return errno_from_vfs(vfs_umount2(target, flags));
}

intptr_t sys_root_switch(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    char target[VFS_PATH_MAX];
    int rc;

    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    rc = mount_cap_check();
    if (rc < 0)
        return rc;
    rc = resolve_user_path((const char *)a0, target, sizeof(target));
    if (rc < 0)
        return rc;
    return errno_from_vfs(vfs_root_switch(target));
}
