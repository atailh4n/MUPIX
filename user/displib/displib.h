/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef DISPLIB_H
#define DISPLIB_H

#include <stdint.h>

/*
 * Small client library for the MUPIX display server.
 *
 * The server is reached through an endpoint descriptor inherited from the
 * process that started the client (the display server passes its own
 * endpoint number as argv[1] to term).  The protocol is in
 * disp_protocol.h.
 *
 *   disp_connect(srv_fd, &surface_fd)
 *       sends CONNECT with a fresh reply endpoint, waits for SURFACE and
 *       returns the transferred surface shm descriptor.  The surface is
 *       DISP_SURFACE_WIDTH x DISP_SURFACE_HEIGHT, 32 bpp (disp_protocol.h).
 *   disp_damage(srv_fd, x, y, w, h)
 *       tells the server which part of the surface changed.
 *   disp_exit(srv_fd)
 *       asks the server to close the session.
 *
 * All return 0 on success, -1 with errno set on failure.
 */

/*
 * Fixed user addresses the display demo uses.  Both are far above the
 * loaded image (4 MiB) and the heap, and below the stack (top-down mmap
 * area), on i386 (3 GiB user limit) and riscv64 (256 GiB USER_TOP).
 */
#define DISP_FB_VA      ((void *)(uintptr_t)0x20000000u)
#define DISP_SURFACE_VA ((void *)(uintptr_t)0x30000000u)

int disp_connect(int srv_fd, int *surface_fd);
int disp_damage(int srv_fd, int x, int y, int w, int h);
int disp_exit(int srv_fd);

#endif /* DISPLIB_H */
