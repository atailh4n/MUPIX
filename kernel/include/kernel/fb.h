/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_FB_H
#define KERNEL_FB_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#include <kernel/types.h>

/**
 * Linear framebuffer driver (generic kernel side).
 *
 * The drawing code here knows only a struct fb_info: a virtual base
 * address, the geometry, and the colour layout.  Mapping the device and
 * choosing those values is the architecture's job: the Multiboot
 * framebuffer on i386 and virtio-gpu on both architectures (the shared
 * core in kernel/gpu/virtio_gpu.c).
 *
 * Every drawing primitive is clipped against the geometry: a pixel
 * outside the screen is dropped, never written.
 *
 * Colour is a 0xRRGGBB value in the canonical byte order; the driver
 * extracts the channels and shifts them into the device's own bit
 * positions (Multiboot colour info), so a channel at any position or
 * size works.
 */

/* Size of one character cell in pixels: the embedded 8x8 font. */
#define FB_FONT_WIDTH  8
#define FB_FONT_HEIGHT 8

struct fb_info {
    /* Virtual address of pixel (0, 0); NULL when there is no framebuffer. */
    uintptr_t addr;
    /*
     * Physical address of pixel (0, 0).  Set by the architecture that maps
     * the framebuffer; the display object adopts these frames into a shm
     * object so userland can map them.  0 means "not mappable".
     */
    phys_addr_t phys;
    uint32_t width;     /* pixels per line */
    uint32_t height;    /* lines */
    uint32_t pitch;     /* bytes per line (>= width * bytes_per_pixel) */
    uint32_t bpp;       /* bits per pixel: 16, 24 or 32 */
    uint8_t  red_pos;    /* bit position of the red channel */
    uint8_t  red_mask;   /* channel width in bits */
    uint8_t  green_pos;
    uint8_t  green_mask;
    uint8_t  blue_pos;
    uint8_t  blue_mask;
};

/* Bytes per pixel, derived from bpp (0 for an unsupported depth). */
static inline uint32_t fb_bytes_per_pixel(uint32_t bpp)
{
    return (bpp >= 8) ? bpp / 8 : 0;
}

/* True when the descriptor describes a framebuffer this driver can draw to. */
static inline bool fb_valid(const struct fb_info *fb)
{
    if (!fb || fb->addr == 0 || fb->width == 0 || fb->height == 0)
        return false;
    if (fb->bpp != 16 && fb->bpp != 24 && fb->bpp != 32)
        return false;
    return fb->pitch >= fb->width * fb_bytes_per_pixel(fb->bpp);
}

/**
 * fb_convert_color - Pack an 0xRRGGBB colour into the device pixel format
 *
 * Pure helper (no memory access), shared by the drawing code and the host
 * test: each channel is scaled to its mask width and shifted to its bit
 * position.  A mask of 0 leaves that channel out.
 */
uint32_t fb_convert_color(const struct fb_info *fb, uint32_t rgb);

/**
 * fb_pixel_offset - Byte offset of pixel (x, y), or (size_t)-1 when the
 * coordinate is outside the screen or the descriptor is not usable.
 *
 * Pure helper: exercises pitch handling and clipping without touching
 * video memory.
 */
size_t fb_pixel_offset(const struct fb_info *fb, uint32_t x, uint32_t y);

/**
 * fb_init - Adopt a framebuffer descriptor as the active screen
 *
 * Validates @fb (see fb_valid) and copies it.  Returns false when the
 * descriptor is unusable, in which case the framebuffer stays inactive
 * and every drawing call becomes a no-op.
 */
bool fb_init(const struct fb_info *fb);

/* The active framebuffer, or NULL when none was adopted. */
const struct fb_info *fb_active(void);

/* fb_putpixel - Draw one 0xRRGGBB pixel; out-of-bounds coordinates are dropped. */
void fb_putpixel(uint32_t x, uint32_t y, uint32_t rgb);

/* fb_fill_rect - Fill [x, x+w) x [y, y+h), clipped to the screen. */
void fb_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t rgb);

/*
 * fb_draw_char - Draw one glyph of the embedded 8x8 font
 *
 * Only the set bits of the glyph are painted, so the cell background is
 * left untouched (the text console clears its own cells).
 */
void fb_draw_char(uint32_t x, uint32_t y, char c, uint32_t rgb);

/* fb_draw_text - Draw @s starting at (x, y); '\n' moves to the next line. */
void fb_draw_text(uint32_t x, uint32_t y, const char *s, uint32_t rgb);

/*
 * fb_scroll - Move the content up by one text row
 *
 * Shifts every line up by FB_FONT_HEIGHT pixels and blanks the last one.
 * Used by the framebuffer text console; the lines are copied with memcpy,
 * honouring pitch.
 */
void fb_scroll(uint32_t rgb_background);

/*
 * arch_fb_flush - Push a damaged rectangle to the display, if it needs it
 *
 * A real linear framebuffer is the display: drawing is enough and the hook
 * is a no-op.  A virtual display (virtio-gpu) only shows what the host is
 * told changed, so the hook forwards the rectangle to the driver.
 * Coordinates are already clamped by the caller.
 */
void arch_fb_flush(uint32_t x, uint32_t y, uint32_t w, uint32_t h);

#endif /* KERNEL_FB_H */
