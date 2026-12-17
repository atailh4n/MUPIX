/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef _DISPLAY_H
#define _DISPLAY_H

#include <stdint.h>

/*
 * Display capability (syscalls 55..58, sdk/ABI.md).
 *
 * The display object is the user-space face of the framebuffer.  The
 * capability is an ordinary descriptor inherited from init as fd 3 (the
 * shell then execs the display server, which inherits it through exec).
 *
 *   display_info(fd, &info)          geometry of the framebuffer
 *   display_map(fd, vaddr, writable) map its frames at a free user address
 *   display_flush(fd, x, y, w, h)    push a damaged rectangle to the host
 *   display_read_input(fd, buf, n)   blocking console input, one byte
 *
 * The first successful display_map() detaches the kernel font console:
 * user space owns the pixels from then on.  Mappings are shared-memory
 * VMAs (shm_map machinery): unmap them with shm_unmap() and do not expect
 * them across fork/exec.  display_flush is a no-op on i386 (the
 * framebuffer is directly visible) and forwards to virtio-gpu on riscv64.
 *
 * Return values follow the libc convention: 0 or a byte count on success,
 * -1 with errno set on failure.
 */

struct mupix_display_info {
    uint32_t width;  /* pixels per line */
    uint32_t height; /* lines */
    uint32_t pitch;  /* bytes per line */
    uint32_t bpp;    /* bits per pixel (16, 24 or 32) */
};

/*
 * Conventional descriptor the kernel installs the display capability on
 * in init (after the three standard descriptors).  It survives exec, so
 * init -> shell -> display server all see it at this number.
 */
#define MUPIX_DISPLAY_FD 3

int display_info(int fd, struct mupix_display_info *out);
int display_map(int fd, void *vaddr, int writable);
int display_flush(int fd, int x, int y, int w, int h);
int display_read_input(int fd, char *buf, int len);

#endif /* _DISPLAY_H */
