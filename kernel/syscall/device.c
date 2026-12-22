// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stddef.h>
#include <stdint.h>

#include <arch/paging.h>

#include <kernel/device.h>
#include <kernel/errno.h>
#include <kernel/fd.h>
#include <kernel/kmalloc.h>
#include <kernel/shmem.h>

#include "internal.h"

/*
 * Device capabilities (76..81, kernel/device/device.c and kernel/mm/shmem.c).
 *
 * Every handler validates the descriptor through the object layer (the
 * handle's access mask is the capability) and returns a negative errno
 * unchanged.  dma_phys returns a physical address: it is a success value,
 * not an errno, unless it falls in the negative-errno range (a buffer at
 * the very top of the 32-bit physical space; see sdk/ABI.md 7.3).
 */
intptr_t sys_mmio_map(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                      uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    int fd;
    if (arg_to_fd(a0, &fd) < 0)
        return -EBADF;
    return device_mmio_map(fd, a1);
}

intptr_t sys_io_in(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;
    int fd;
    uint32_t port, width;
    if (arg_to_fd(a0, &fd) < 0)
        return -EBADF;
    if (arg_to_u32(a1, &port) < 0 || arg_to_u32(a2, &width) < 0)
        return -EINVAL;
    return device_io_in(fd, port, width);
}

intptr_t sys_io_out(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a4; (void)a5;
    int fd;
    uint32_t port, width, val;
    if (arg_to_fd(a0, &fd) < 0)
        return -EBADF;
    if (arg_to_u32(a1, &port) < 0 || arg_to_u32(a2, &width) < 0 ||
        arg_to_u32(a3, &val) < 0)
        return -EINVAL;
    return device_io_out(fd, port, width, val);
}

intptr_t sys_dma_create(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                        uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return dma_create((size_t)a0);
}

intptr_t sys_dma_phys(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                      uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    phys_addr_t pa = 0;
    int fd, rc;

    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    if (arg_to_fd(a0, &fd) < 0)
        return -EBADF;
    rc = dma_phys(fd, &pa);
    return rc < 0 ? rc : (intptr_t)pa;
}

intptr_t sys_device_open(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    char name[256];
    uint32_t access;

    (void)a2; (void)a3; (void)a4; (void)a5;
    if (arg_to_u32(a1, &access) < 0)
        return -EINVAL;
    {
        const int nrc = strncpy_from_user(name, (const char *)a0, sizeof(name));
        if (nrc < 0)
            return nrc;
    }
    return device_open(name, access);
}

/*
 * Dynamic Device Manager & Driver SDK hardware resources (syscalls 97..106,
 * kernel/device/device.c).
 */
intptr_t sys_device_list(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    uint32_t max;
    uint64_t seq = 0;
    int count;

    (void)a3; (void)a4; (void)a5;
    if (arg_to_u32(a1, &max) < 0)
        return -EINVAL;
    if (max > DEVICE_MAX)
        max = DEVICE_MAX;
    if (max > 0 && (a0 == 0 ||
        !paging_user_range_ok(a0, (size_t)max * sizeof(mupix_device_info_t), true)))
        return -EFAULT;
    if (a2 != 0 && !paging_user_range_ok(a2, sizeof(uint64_t), true))
        return -EFAULT;

    mupix_device_info_t *snap = NULL;
    if (max > 0)
    {
        snap = (mupix_device_info_t *)kmalloc((size_t)max * sizeof(*snap));
        if (!snap)
            return -ENOMEM;
    }

    count = device_list(snap, max, &seq);
    if (count < 0)
    {
        kfree(snap);
        return count;
    }

    if (count > 0 && copy_to_user((void *)a0, snap,
                                  (size_t)count * sizeof(*snap)) < 0)
    {
        kfree(snap);
        return -EFAULT;
    }
    kfree(snap);

    if (a2 != 0 && copy_to_user((void *)a2, &seq, sizeof(seq)) < 0)
        return -EFAULT;
    return count;
}

intptr_t sys_device_claim(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    uint32_t dev_id, expected_gen, access;
    uint32_t owner_gen = 0;
    int fd;

    (void)a4; (void)a5;
    if (arg_to_u32(a0, &dev_id) < 0 || arg_to_u32(a1, &expected_gen) < 0 ||
        arg_to_u32(a2, &access) < 0)
        return -EINVAL;
    if (a3 != 0 && !paging_user_range_ok(a3, sizeof(uint32_t), true))
        return -EFAULT;

    fd = device_claim(dev_id, expected_gen, access, &owner_gen);
    if (fd < 0)
        return fd;

    if (a3 != 0 && copy_to_user((void *)a3, &owner_gen, sizeof(owner_gen)) < 0)
    {
        device_release(fd);
        fd_close(fd);
        return -EFAULT;
    }
    return fd;
}

intptr_t sys_device_release(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                            uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    int fd;

    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    if (arg_to_fd(a0, &fd) < 0)
        return -EBADF;
    return device_release(fd);
}

intptr_t sys_device_poll_event(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                               uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    uint64_t after_seq = 0;
    mupix_device_event_t ev;
    int rc;

    (void)a2; (void)a3; (void)a4; (void)a5;
    if (a0 == 0 || a1 == 0 ||
        !paging_user_range_ok(a0, sizeof(uint64_t), true) ||
        !paging_user_range_ok(a1, sizeof(ev), true))
        return -EFAULT;

    if (copy_from_user(&after_seq, (const void *)a0, sizeof(after_seq)) < 0)
        return -EFAULT;

    rc = device_poll_event(&after_seq, &ev);
    if (rc < 0)
        return rc;

    if (copy_to_user((void *)a1, &ev, sizeof(ev)) < 0 ||
        copy_to_user((void *)a0, &after_seq, sizeof(after_seq)) < 0)
        return -EFAULT;
    return 0;
}

intptr_t sys_device_irq_wait(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                             uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    int fd = 0;
    uint32_t timeout_ms = 0;
    uint32_t count = 0;
    int rc;

    (void)a3; (void)a4; (void)a5;
    if (arg_to_fd(a0, &fd) < 0)
        return -EBADF;
    if (arg_to_u32(a1, &timeout_ms) < 0)
        return -EINVAL;

    rc = device_irq_wait(fd, timeout_ms, &count);
    if (rc < 0)
        return rc;
    if (a2 != 0 && copy_to_user((void *)a2, &count, sizeof(count)) < 0)
        return -EFAULT;
    return 0;
}

intptr_t sys_device_irq_ack(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                            uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    int fd = 0;

    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    if (arg_to_fd(a0, &fd) < 0)
        return -EBADF;
    return device_irq_ack(fd);
}

intptr_t sys_device_dma_alloc(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                              uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    int fd = 0;
    uint32_t flags = 0;

    (void)a3; (void)a4; (void)a5;
    if (arg_to_fd(a0, &fd) < 0)
        return -EBADF;
    if (arg_to_u32(a2, &flags) < 0)
        return -EINVAL;
    return device_dma_alloc(fd, (size_t)a1, flags);
}

intptr_t sys_device_dma_quiesce(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    int fd = 0;

    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    if (arg_to_fd(a0, &fd) < 0)
        return -EBADF;
    return device_dma_quiesce(fd);
}

intptr_t sys_device_mmio_unmap(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                               uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    int fd = 0;

    (void)a2; (void)a3; (void)a4; (void)a5;
    if (arg_to_fd(a0, &fd) < 0)
        return -EBADF;
    return device_mmio_unmap(fd, a1);
}

intptr_t sys_device_info(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    int fd = 0;
    mupix_device_info_t info;
    int rc;

    (void)a2; (void)a3; (void)a4; (void)a5;
    if (arg_to_fd(a0, &fd) < 0)
        return -EBADF;
    if (a1 == 0)
        return -EFAULT;

    rc = device_get_info(fd, &info);
    if (rc < 0)
        return rc;
    if (copy_to_user((void *)a1, &info, sizeof(info)) < 0)
        return -EFAULT;
    return 0;
}

intptr_t sys_device_pci_read(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                             uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    int fd = 0;
    uint32_t offset = 0, width = 0, val = 0;
    int rc;

    (void)a4; (void)a5;
    if (arg_to_fd(a0, &fd) < 0)
        return -EBADF;
    if (arg_to_u32(a1, &offset) < 0 || arg_to_u32(a2, &width) < 0)
        return -EINVAL;
    if (a3 == 0 || !paging_user_range_ok(a3, sizeof(uint32_t), true))
        return -EFAULT;

    rc = device_pci_read(fd, offset, width, &val);
    if (rc < 0)
        return rc;
    if (copy_to_user((void *)a3, &val, sizeof(val)) < 0)
        return -EFAULT;
    return 0;
}

/* Init device policy: device_set_security(match, uid, gid, mode). */
intptr_t sys_device_set_security(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                 uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    char match[DEVICE_NAME_MAX];
    uint32_t uid, gid, mode;

    (void)a4; (void)a5;
    if (a0 == 0)
        return -EFAULT;
    if (strncpy_from_user(match, (const char *)a0, sizeof(match)) < 0)
        return -EFAULT;
    if (arg_to_u32(a1, &uid) < 0 || arg_to_u32(a2, &gid) < 0 ||
        arg_to_u32(a3, &mode) < 0)
        return -EINVAL;
    return device_set_security(match, (uid_t)uid, (gid_t)gid, mode);
}
