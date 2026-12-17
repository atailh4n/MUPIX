/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef DISP_PROTOCOL_H
#define DISP_PROTOCOL_H

#include <stdint.h>

/*
 * MUPIX display server protocol, version 1.
 *
 * TRANSPORT
 *   A MUPIX IPC endpoint (kernel/ipc/ipc.c).  One message is the kernel's
 *   four machine words (uintptr_t m0..m3) plus at most one transferred
 *   capability (a descriptor).  m0 is always the message type.  The
 *   payload is native-endian and machine-word sized, exactly like IPC
 *   itself: it is not portable between i386 and riscv64.
 *
 * MESSAGES
 *
 *   CONNECT  client -> server
 *     m0 = DISP_MSG_CONNECT
 *     cap = the client's reply endpoint (transferred capability)
 *     The server creates the client's surface and answers on that
 *     endpoint with SURFACE.  The client's endpoint is one-shot.
 *
 *   SURFACE  server -> client
 *     m0 = DISP_MSG_SURFACE
 *     m1 = width in pixels, m2 = height in pixels
 *     m3 = stride in bytes (width * 4 for the 32-bpp surface)
 *     cap = the surface shm descriptor
 *     The client maps the shm (shm_map, writable) and draws 32-bpp
 *     pixels in the canonical 0x00RRGGBB format (the same format the
 *     display server's drawing helpers use).
 *
 *   DAMAGE   client -> server
 *     m0 = DISP_MSG_DAMAGE
 *     m1 = x, m2 = y, m3 = DISP_PACK_SIZE(w, h)
 *     The rectangle is in surface coordinates.  The server composites
 *     the surface into its window and flushes the rectangle.
 *
 *   KEY      input forwarder -> server
 *     m0 = DISP_MSG_KEY, m1 = the byte (0..255)
 *
 *   EXIT     client -> server
 *     m0 = DISP_MSG_EXIT
 *
 * Every message without a capability passes -1 as the capability.
 */

#define DISP_PROTOCOL_VERSION 1u

#define DISP_MSG_CONNECT 1u
#define DISP_MSG_SURFACE 2u
#define DISP_MSG_DAMAGE  3u
#define DISP_MSG_KEY     4u
#define DISP_MSG_EXIT    5u

/* Default surface the server hands out: 320x200, 32 bits per pixel. */
#define DISP_SURFACE_WIDTH  320u
#define DISP_SURFACE_HEIGHT 200u
#define DISP_SURFACE_BPP    32u
#define DISP_SURFACE_STRIDE (DISP_SURFACE_WIDTH * 4u)

/* Pack a rectangle size into one machine word (16 bits per dimension). */
static inline uintptr_t disp_pack_size(uint32_t w, uint32_t h)
{
    return ((uintptr_t)(w & 0xFFFFu) << 16) | (uintptr_t)(h & 0xFFFFu);
}

static inline uint32_t disp_unpack_w(uintptr_t v)
{
    return (uint32_t)((v >> 16) & 0xFFFFu);
}

static inline uint32_t disp_unpack_h(uintptr_t v)
{
    return (uint32_t)(v & 0xFFFFu);
}

#endif /* DISP_PROTOCOL_H */
