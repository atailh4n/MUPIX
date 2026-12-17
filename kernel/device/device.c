// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/device.h>

#include <kernel/console.h>
#include <kernel/errno.h>
#include <kernel/errno_map.h>
#include <kernel/fd.h>
#include <kernel/object.h>
#include <kernel/process.h>
#include <kernel/sched.h>
#include <kernel/task.h>
#include <kernel/vma.h>

#include <arch/paging.h>

#if defined(__i386__) || defined(__x86_64__)
#include <arch/io.h>
#endif

#include <string.h>

/*
 * Device objects and the device window syscalls (see kernel/device.h).
 *
 * BODY
 *   The static description of the hardware window: name, kind, MMIO base
 *   and size, I/O port base and size, IRQ.  Nothing here is allocated per
 *   mapping; the window is a property of the machine.
 *
 * LIFETIME
 *   device_register() fills a static table while the drivers probe (before
 *   the object manager exists on both arches).  device_init() creates one
 *   object per entry, names it in /devices and keeps one kernel reference,
 *   because a name is a WEAK reference: dropping it would destroy the
 *   object and unlink the name.  The objects live for the life of the
 *   kernel.
 *
 * ACCESS
   A handle to a device object is the capability.  mmio_map needs
 *   READ|WRITE, io_in READ, io_out WRITE; the object security (owner 0,
 *   mode 0) is applied once, when the handle is opened, exactly like every
 *   other object in the manager.  A process that did not obtain the handle
 *   (and was not handed one) cannot reach the device.
 *
 * MAPPING LIFETIME
 *   mmio_map records the mapping as a VMA_KIND_DEVICE node holding one
 *   reference on the device object.  That makes the existing object-aware
 *   teardown paths (munmap, exec, reap) clear the PTEs without returning
 *   the device frames to the PMM, which paging_destroy_dir() would
 *   otherwise do through the still-present leaves.  fork does not inherit
 *   the mapping: the VMA is skipped by vma_clone and process_fork()
 *   discards the eagerly copied pages (see process.c).
 */

typedef struct device_body
{
    const char *name;
    phys_addr_t mmio_base;
    size_t mmio_size;
    uint32_t io_base;
    uint32_t io_size;
    uint32_t irq;
    uint32_t kind;
} device_body_t;

static object_type_t device_object_type = {
    .name = "device",
    .parse = NULL,  /* a device cannot contain a path */
    .destroy = NULL, /* the body owns no resources */
};

/* Boot-time registry, filled by the drivers before the object manager. */
static device_desc_t device_registry[DEVICE_MAX];
static uint32_t device_registry_count;

/* Live objects: one kernel reference each keeps the weak names valid. */
static object_header_t *device_directory;
static object_header_t *device_objects[DEVICE_MAX];
static uint32_t device_object_count;

int device_register(const device_desc_t *desc)
{
    if (!desc || !desc->name || desc->name[0] == '\0')
        return -1;
    if (device_registry_count >= DEVICE_MAX)
        return -1;

    for (uint32_t i = 0; i < device_registry_count; i++)
    {
        if (strcmp(device_registry[i].name, desc->name) == 0)
            return -1; /* one object per name */
    }

    device_registry[device_registry_count++] = *desc;
    return 0;
}

/* One line per device: the name and the window a server can drive. */
static void device_print(const device_body_t *dev)
{
    console_puts("[OK] device: /devices/");
    console_puts(dev->name);
    console_puts(" (");

    switch (dev->kind)
    {
    case DEVICE_KIND_BLOCK: console_puts("block"); break;
    case DEVICE_KIND_NET:   console_puts("net");   break;
    case DEVICE_KIND_GPU:   console_puts("gpu");   break;
    default:                console_puts("device"); break;
    }

    if (dev->mmio_size != 0)
    {
        console_puts(", mmio 0x");
        console_put_hex((uintptr_t)dev->mmio_base);
        console_puts("-0x");
        console_put_hex((uintptr_t)(dev->mmio_base + dev->mmio_size - 1));
    }
    if (dev->io_size != 0)
    {
        console_puts(", io 0x");
        console_put_hex(dev->io_base);
        console_puts("-0x");
        console_put_hex(dev->io_base + dev->io_size - 1);
    }
    console_puts(")\n");
}

int device_init(void)
{
    object_security_t security;

    if (device_directory)
        return 0;

    /*
     * The container itself is world-readable: resolving a path only walks
     * names, and each device object still decides access on its own.
     */
    security.owner_id = 0;
    security.mode = OBJECT_ACCESS_READ;

    device_directory = object_directory_create(&security);
    if (!device_directory)
        return -1;

    if (object_insert(device_directory, object_root(), "devices") != OBJ_OK)
    {
        object_dereference(device_directory);
        device_directory = NULL;
        return -1;
    }

    for (uint32_t i = 0; i < device_registry_count; i++)
    {
        const device_desc_t *desc = &device_registry[i];
        object_header_t *object;
        device_body_t *body;

        /* Hardware belongs to root: owner uid 0, nothing for others. */
        security.owner_id = 0;
        security.mode = 0;

        object = object_create(&device_object_type, sizeof(device_body_t),
                               &security);
        if (!object)
            continue;

        body = object_body(object);
        body->name = desc->name;
        body->mmio_base = desc->mmio_base;
        body->mmio_size = desc->mmio_size;
        body->io_base = desc->io_base;
        body->io_size = desc->io_size;
        body->irq = desc->irq;
        body->kind = desc->kind;

        if (object_insert(object, device_directory, desc->name) != OBJ_OK)
        {
            object_dereference(object);
            continue;
        }

        /* The namespace is weak; this reference is what keeps it alive. */
        device_objects[device_object_count++] = object;
        device_print(body);
    }

    return 0;
}

/* Resolve @fd to a REFERENCED device object, requiring @access on the handle. */
static object_header_t *device_from_fd(int fd, uint32_t access)
{
    object_header_t *object = fd_get_object(fd, access);

    if (!object)
        return NULL;
    if (object->type != &device_object_type)
    {
        object_dereference(object);
        return NULL;
    }

    return object;
}

static int device_name_valid(const char *name)
{
    if (!name || name[0] == '\0')
        return 0;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return 0;
    for (const char *p = name; *p; p++)
    {
        if (*p == '/')
            return 0;
    }
    return 1;
}

int device_open(const char *name, uint32_t access)
{
    if (!device_name_valid(name))
        return -EINVAL;
    if (access == 0)
        return -EACCES;
    if (!device_directory)
        return -ENODEV;

    return fd_open_object_at(device_directory, name, access);
}

int device_mmio_map(int dev_fd, uintptr_t vaddr)
{
    process_t *self = current_proc();
    object_header_t *object =
        device_from_fd(dev_fd, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE);
    device_body_t *dev;
    phys_addr_t base;
    size_t len;

    if (!self || !object)
    {
        object_dereference(object);
        return -EINVAL;
    }

    dev = object_body(object);
    if (!dev)
    {
        object_dereference(object);
        return -EINVAL;
    }
    if (dev->mmio_size == 0)
    {
        object_dereference(object);
        return -ENODEV; /* no memory-mapped window (e.g. ATA) */
    }

    /* Map whole pages: the window may start mid-page. */
    base = dev->mmio_base & ~(phys_addr_t)(DEVICE_PAGE_SIZE - 1);
    len = dev->mmio_size + (size_t)(dev->mmio_base - base);
    if (len < dev->mmio_size)
    {
        object_dereference(object);
        return -EINVAL;
    }
    len = (len + DEVICE_PAGE_SIZE - 1) & ~(size_t)(DEVICE_PAGE_SIZE - 1);
    if (len == 0)
    {
        object_dereference(object);
        return -EINVAL;
    }

    if (!device_mmio_area_ok(vaddr, len, DEVICE_MMIO_AREA_BASE,
                             DEVICE_MMIO_AREA_SIZE))
    {
        object_dereference(object);
        return -EINVAL;
    }

    spin_lock(&self->mm_lock);

    if (vma_find_overlap(self->vmas, vaddr, vaddr + len) ||
        !paging_user_range_free(vaddr, len))
    {
        spin_unlock(&self->mm_lock);
        object_dereference(object);
        return -EINVAL;
    }

    for (size_t off = 0; off < len; off += DEVICE_PAGE_SIZE)
    {
        const uintptr_t va = vaddr + off;
        const phys_addr_t pa = base + off;
        int map_rc;

#if defined(__i386__)
        map_rc = map_page((uint32_t)va, (uint32_t)pa,
                          PAGING_PAGE_PRESENT | PAGING_PAGE_RW |
                              PAGING_PAGE_USER | PAGING_PAGE_PCD);
#elif defined(__x86_64__)
        map_rc = map_user_page((uint64_t)va, (uint64_t)pa,
                               PAGING_PAGE_R | PAGING_PAGE_W |
                                   PAGING_PAGE_UNCACHED);
#else
        map_rc = map_user_page((uint64_t)va, (uint64_t)pa,
                               PAGING_PAGE_R | PAGING_PAGE_W);
#endif
        if (map_rc < 0)
        {
            if (off > 0)
                paging_user_unmap_range(paging_current_dir_phys(), vaddr, off);
            spin_unlock(&self->mm_lock);
            object_dereference(object);
            return -ENOMEM;
        }
    }

    /*
     * The node holds one reference on the device object: it keeps the
     * capability alive while mapped and marks the mapping as object-backed
     * for every teardown path (they unmap without freeing the frames).
     */
    object_reference(object);
    if (vma_add(&self->vmas, vaddr, vaddr + len,
                VMA_PROT_READ | VMA_PROT_WRITE, 0, VMA_KIND_DEVICE,
                object) < 0)
    {
        paging_user_unmap_range(paging_current_dir_phys(), vaddr, len);
        object_dereference(object);
        spin_unlock(&self->mm_lock);
        object_dereference(object);
        return -ENOMEM;
    }

    spin_unlock(&self->mm_lock);
    object_dereference(object);
    return 0;
}

int device_io_in(int dev_fd, uint32_t port, uint32_t width)
{
    object_header_t *object = device_from_fd(dev_fd, OBJECT_ACCESS_READ);
    device_body_t *dev;
    int rc;

    if (!object)
        return -EINVAL;
    dev = object_body(object);
    if (!dev)
    {
        object_dereference(object);
        return -EINVAL;
    }

#if !defined(__i386__) && !defined(__x86_64__)
    (void)port;
    (void)width;
    rc = -ENODEV; /* no port I/O space exists on riscv64 */
#else
    if (!device_port_range_ok(port, width, dev->io_base, dev->io_size))
    {
        rc = -EINVAL;
    }
    else
    {
        switch (width)
        {
        case 1: rc = inb((uint16_t)port); break;
        case 2: rc = inw((uint16_t)port); break;
        case 4: rc = (int)inl((uint16_t)port); break;
        default: rc = -EINVAL; break;
        }
    }
#endif
    object_dereference(object);
    return rc;
}

int device_io_out(int dev_fd, uint32_t port, uint32_t value, uint32_t width)
{
    object_header_t *object = device_from_fd(dev_fd, OBJECT_ACCESS_WRITE);
    device_body_t *dev;
    int rc;

    if (!object)
        return -EINVAL;
    dev = object_body(object);
    if (!dev)
    {
        object_dereference(object);
        return -EINVAL;
    }

#if !defined(__i386__) && !defined(__x86_64__)
    (void)port;
    (void)value;
    (void)width;
    rc = -ENODEV; /* no port I/O space exists on riscv64 */
#else
    if (!device_port_range_ok(port, width, dev->io_base, dev->io_size))
    {
        rc = -EINVAL;
    }
    else
    {
        switch (width)
        {
        case 1: outb((uint16_t)port, (uint8_t)value); rc = 0; break;
        case 2: outw((uint16_t)port, (uint16_t)value); rc = 0; break;
        case 4: outl((uint16_t)port, value); rc = 0; break;
        default: rc = -EINVAL; break;
        }
    }
#endif
    object_dereference(object);
    return rc;
}
