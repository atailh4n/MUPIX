// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/display.h>

#include <kernel/console.h>
#include <kernel/errno.h>
#include <kernel/fb.h>
#include <kernel/fb_console.h>
#include <kernel/fd.h>
#include <kernel/object.h>
#include <kernel/shmem.h>
#include <kernel/syscall.h>
#include <kernel/task.h>

#include <arch/paging.h>
#include <arch/spinlock.h>

/*
 * The display object (see kernel/display.h).
 *
 * BODY
 *   shm     an adopted shm object over the framebuffer frames.  Adopted
 *           means the shm destroy callback never pmm_free()s them: the
 *           framebuffer belongs to the gpu driver / MMIO for the life of
 *           the machine.
 *   width/height/pitch/bpp   the fb geometry, copied once at boot
 *   lock    protects shm/geometry/console_detached
 *
 * LIFETIME
 *   display_init() creates the object and keeps the creation reference
 *   in display_object.  display_install_fd_current() moves it into init's
 *   descriptor table; after that the capability (and its copies through
 *   fork/exec) is the only owner.
 *
 * The fb console is detached exactly once, on the first successful
 * user mapping of the frames.
 */

typedef struct display_body
{
    spinlock_t lock;
    object_header_t *shm;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t bpp;
    uint8_t console_detached;
} display_body_t;

static void display_destroy(object_header_t *object);

static object_type_t display_object_type = {
    .name = "display",
    .parse = NULL, /* a display cannot contain a path */
    .destroy = display_destroy,
};

/* Creation reference until init gets the capability, then NULL. */
static object_header_t *display_object;

static void display_destroy(object_header_t *object)
{
    display_body_t *display = object_body(object);

    if (!display)
        return;

    if (display->shm)
    {
        object_dereference(display->shm);
        display->shm = NULL;
    }
}

/* Resolve @fd to a REFERENCED display object, requiring @access on the handle. */
static object_header_t *display_from_fd(int fd, uint32_t access)
{
    object_header_t *object = fd_get_object(fd, access);

    if (!object)
        return NULL;
    if (object->type != &display_object_type)
    {
        object_dereference(object);
        return NULL;
    }

    return object;
}

int display_init(void)
{
    const struct fb_info *fb = fb_active();
    object_security_t security;
    object_header_t *object;
    display_body_t *display;
    size_t span;

    if (!fb || fb->phys == 0)
    {
        console_puts("[--] display: no framebuffer, no display object\n");
        return -1;
    }

    span = (size_t)fb->pitch * fb->height;

    /* The framebuffer frames, adopted (never freed by the shm destroy). */
    object_header_t *shm = shm_adopt(fb->phys, span);
    if (!shm)
    {
        console_puts("[--] display: cannot adopt the framebuffer frames\n");
        return -1;
    }

    /* Owned by the kernel identity; the handle is the capability. */
    object_security_init(&security, 0, 0, 0600);

    object = object_create(&display_object_type, sizeof(display_body_t),
                           &security);
    if (!object)
    {
        object_dereference(shm);
        return -1;
    }

    display = object_body(object);
    display->lock = (spinlock_t)SPINLOCK_INIT;
    display->shm = shm;
    display->width = fb->width;
    display->height = fb->height;
    display->pitch = fb->pitch;
    display->bpp = fb->bpp;
    display->console_detached = 0;

    display_object = object;

    console_puts("[OK] display: ");
    console_putdec(display->width);
    console_puts("x");
    console_putdec(display->height);
    console_puts(" bpp ");
    console_putdec(display->bpp);
    console_puts(" pitch ");
    console_putdec(display->pitch);
    console_puts(", fb phys 0x");
    console_put_hex((uintptr_t)fb->phys);
    console_puts("\n");
    return 0;
}

int display_install_fd_current(void)
{
    object_header_t *object = display_object;
    int fd;

    if (!object)
        return -1;

    /*
     * The fd table takes one reference on success; keep the creation
     * reference until then so a failure can still clean up.
     */
    object_reference(object);
    fd = fd_install_object(object, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE |
                                       OBJECT_ACCESS_TRANSFER);
    if (fd < 0)
        object_dereference(object);

    display_object = NULL;
    object_dereference(object); /* the creation reference */

    return fd;
}

int display_info(int fd, struct mupix_display_info *out)
{
    object_header_t *object = display_from_fd(fd, OBJECT_ACCESS_READ);
    struct mupix_display_info info;
    display_body_t *display;
    int rc;

    if (!object)
        return -EINVAL;
    if (!out)
    {
        object_dereference(object);
        return -EFAULT;
    }

    display = object_body(object);
    info.width = display->width;
    info.height = display->height;
    info.pitch = display->pitch;
    info.bpp = display->bpp;
    object_dereference(object);

    rc = copy_to_user(out, &info, sizeof(info));
    return rc < 0 ? -EFAULT : 0;
}

int display_map(int fd, uintptr_t vaddr, int writable)
{
    const uint32_t access = OBJECT_ACCESS_READ |
                            (writable ? OBJECT_ACCESS_WRITE : 0);
    object_header_t *object = display_from_fd(fd, access);
    display_body_t *display;
    uint32_t flags;
    uint32_t irq;
    int detach = 0;

    if (!object)
        return -EINVAL;

    display = object_body(object);
    if (!display || !display->shm)
    {
        object_dereference(object);
        return -EINVAL;
    }

    flags = (writable ? SHM_MAP_WRITABLE : 0) | SHM_MAP_UNCACHED;
    if (shm_map_object(display->shm, vaddr, flags) < 0)
    {
        object_dereference(object);
        return -EINVAL;
    }

    spin_lock_irqsave(&display->lock, &irq);
    if (!display->console_detached)
    {
        display->console_detached = 1;
        detach = 1;
    }
    spin_unlock_irqrestore(&display->lock, irq);
    object_dereference(object);

    /* User space owns the pixels from here on. */
    if (detach)
        fb_console_detach();

    return 0;
}

int display_flush(int fd, int x, int y, int w, int h)
{
    object_header_t *object = display_from_fd(fd, OBJECT_ACCESS_WRITE);
    display_body_t *display;
    int64_t x0, y0, w0, h0;

    if (!object)
        return -EINVAL;

    display = object_body(object);

    x0 = x;
    y0 = y;
    w0 = w;
    h0 = h;

    if (x0 < 0)
    {
        w0 += x0;
        x0 = 0;
    }
    if (y0 < 0)
    {
        h0 += y0;
        y0 = 0;
    }
    if (w0 <= 0 || h0 <= 0)
    {
        object_dereference(object);
        return 0;
    }

    if (x0 >= display->width || y0 >= display->height)
    {
        object_dereference(object);
        return 0;
    }
    if (w0 > (int64_t)display->width - x0)
        w0 = (int64_t)display->width - x0;
    if (h0 > (int64_t)display->height - y0)
        h0 = (int64_t)display->height - y0;

    object_dereference(object);
    arch_fb_flush((uint32_t)x0, (uint32_t)y0, (uint32_t)w0, (uint32_t)h0);
    return 0;
}

int display_read_input(int fd, char *buf, int len)
{
    object_header_t *object = display_from_fd(fd, OBJECT_ACCESS_READ);
    char ch = 0;
    size_t done = 0;
    int rc;

    if (!object)
        return -EINVAL;
    object_dereference(object);

    if (!buf || len <= 0)
        return -EINVAL;

    /* Read into a kernel bounce byte, then fault-safely copy to user. */
    rc = console_input_read(&ch, 1, &done);
    if (rc < 0)
        return rc;
    if (done > 0 && copy_to_user(buf, &ch, 1) < 0)
        return -EFAULT;

    return (int)done;
}
