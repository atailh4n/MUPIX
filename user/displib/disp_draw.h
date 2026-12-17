/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef DISP_DRAW_H
#define DISP_DRAW_H

#include <stdint.h>

/*
 * Pure pixel helpers for the display server and its clients.
 *
 * A disp_surface describes any linearly mapped image: the framebuffer the
 * server maps through its display capability, or the 32-bpp shm surface it
 * hands to a client.  Colours are the canonical 0xRRGGBB; the helpers
 * convert them to the surface's pixel format (32 and 24 bpp are treated as
 * little-endian BGRX/ BGR, 16 bpp as RGB565 -- the layouts the MUPIX
 * framebuffer drivers produce).
 *
 * No syscalls and no kernel headers: this file is shared by userland and
 * the host test suite.
 */

typedef struct disp_surface
{
    uint8_t *pixels;
    uint32_t width;
    uint32_t height;
    uint32_t pitch; /* bytes per line */
    uint32_t bpp;   /* 16, 24 or 32 */
} disp_surface;

/* Write one canonical 0xRRGGBB pixel; out-of-bounds coordinates are dropped. */
void disp_put_pixel(disp_surface *s, int x, int y, uint32_t rgb);

/* Read one pixel back as canonical 0xRRGGBB (0 outside the surface). */
uint32_t disp_get_pixel(const disp_surface *s, int x, int y);

/* Fill [x, x+w) x [y, y+h), clipped to the surface. */
void disp_fill_rect(disp_surface *s, int x, int y, int w, int h, uint32_t rgb);

/* Draw one 8x8 glyph: @bg fills the cell, @fg paints the set bits. */
void disp_draw_char(disp_surface *s, int x, int y, char c, uint32_t fg,
                    uint32_t bg);

/* Draw a NUL-terminated string, advancing 8 pixels per glyph. */
void disp_draw_text(disp_surface *s, int x, int y, const char *text,
                    uint32_t fg, uint32_t bg);

/*
 * Copy the whole of @src to @dst at (dx, dy), converting the pixel format.
 * The source is clipped against the destination.
 */
void disp_blit(disp_surface *dst, const disp_surface *src, int dx, int dy);

#endif /* DISP_DRAW_H */
