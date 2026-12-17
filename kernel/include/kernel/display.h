/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_DISPLAY_H
#define KERNEL_DISPLAY_H

#include <stdint.h>

/**
 * Display object (kernel/display/display.c).
 *
 * A display is the user-space face of the active linear framebuffer: an
 * object whose body wraps the framebuffer frames in an ADOPTED shm object
 * (shm_adopt: the frames are never returned to the PMM), plus the geometry
 * and a lock.  One capability, installed in init at boot, grants the
 * display server READ|WRITE.
 *
 * The font console detaches the first time a task maps the frames: user
 * space owns the pixels from then on, and the kernel log continues on
 * serial (VGA text on i386 only when there is no framebuffer at all).
 *
 * Syscalls 55..58 (sdk/ABI.md):
 *   55 display_info(fd, struct mupix_display_info *)
 *   56 display_map(fd, vaddr, writable)
 *   57 display_flush(fd, x, y, w, h)
 *   58 display_read_input(fd, buf, len)
 */

/* Shared ABI layout, mirrored in libc/include/display.h. */
struct mupix_display_info {
    uint32_t width;
    uint32_t height;
    uint32_t pitch; /* bytes per line */
    uint32_t bpp;   /* bits per pixel */
};

/**
 * display_init - Create the display object from the active framebuffer
 *
 * Called once from kernel_main() after the framebuffer is up (virtio-gpu,
 * or the Multiboot linear framebuffer on i386) and after the object
 * manager.  Prints one boot line and returns 0, or -1 when there is no
 * usable framebuffer (no display object is created then).
 */
int display_init(void);

/**
 * display_install_fd_current - Hand the display capability to this task
 *
 * Installs the display object in the current task (the init process, just
 * before it execs the first image) as a READ|WRITE descriptor and drops
 * the boot reference.  Returns the fd, or -1 when no display exists.
 * init's exec keeps the descriptor, so the display server inherits it.
 */
int display_install_fd_current(void);

/* Syscall implementations (user pointers are validated here). */
int display_info(int fd, struct mupix_display_info *out);
/*
 * The framebuffer is either device MMIO (the Multiboot VBE screen) or the
 * virtio-gpu backing in RAM: both are mapped uncached on i386.  A process
 * must not fork() while the mapping is live (fork eagerly copies user pages
 * by physical address).  The display server forks its children before
 * mapping for exactly that reason.
 */
int display_map(int fd, uintptr_t vaddr, int writable);
int display_flush(int fd, int x, int y, int w, int h);
int display_read_input(int fd, char *buf, int len);

#endif /* KERNEL_DISPLAY_H */
