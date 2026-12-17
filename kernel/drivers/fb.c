// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/fb.h>
#include <kernel/font8x8.h>
#include <string.h>

/*
 * Framebuffer drawing core (see kernel/fb.h).
 *
 * Everything here works on one copy of the active descriptor in kernel
 * .bss, so a missing or rejected framebuffer turns every call into a
 * cheap no-op instead of a fault: the address is only dereferenced after
 * fb_init() accepted it.
 *
 * The pixel format is described by bit positions and mask sizes, not by
 * a fixed layout: the Multiboot colour info of a VBE mode can put the
 * channels anywhere (e.g. 5-6-5 at 16 bpp, BGR at 24 bpp, ARGB at 32
 * bpp).  fb_convert_color() is the only place that knows about them.
 *
 * A pixel is written one channel-sized store at a time (16-bit or 32-bit
 * when the depth allows it, three byte stores otherwise): the kernel is
 * built without SSE, so nothing here needs vector code, and the stores
 * are naturally aligned for the depths that allow a wide one.
 */

static struct fb_info active;
static bool active_valid;

static inline uint32_t channel_to_mask(uint32_t value, uint8_t mask_size)
{
    /*
     * Scale an 8-bit channel to a mask of @mask_size bits.  Replicating
     * the top bits (the classic 5/6-bit expansion) maps 0xFF to an
     * all-ones field, so white stays white at every depth.
     */
    if (mask_size == 0)
        return 0;
    if (mask_size >= 8)
        return (value << (mask_size - 8)) & ((1u << mask_size) - 1u);

    uint32_t out = 0;
    uint32_t filled = 0;
    while (filled < mask_size)
    {
        out = (out << 8) | value;
        filled += 8;
    }
    /* filled is a multiple of 8 here, so no shift by the full width. */
    return (out >> (filled - mask_size)) & ((1u << mask_size) - 1u);
}

uint32_t fb_convert_color(const struct fb_info *fb, uint32_t rgb)
{
    if (!fb)
        return 0;

    const uint32_t r = (rgb >> 16) & 0xFF;
    const uint32_t g = (rgb >> 8) & 0xFF;
    const uint32_t b = rgb & 0xFF;

    return (channel_to_mask(r, fb->red_mask) << fb->red_pos) |
           (channel_to_mask(g, fb->green_mask) << fb->green_pos) |
           (channel_to_mask(b, fb->blue_mask) << fb->blue_pos);
}

size_t fb_pixel_offset(const struct fb_info *fb, uint32_t x, uint32_t y)
{
    if (!fb_valid(fb))
        return (size_t)-1;
    if (x >= fb->width || y >= fb->height)
        return (size_t)-1;

    return (size_t)y * fb->pitch + (size_t)x * fb_bytes_per_pixel(fb->bpp);
}

bool fb_init(const struct fb_info *fb)
{
    active_valid = false;

    if (!fb_valid(fb))
        return false;

    active = *fb;
    active_valid = true;
    return true;
}

const struct fb_info *fb_active(void)
{
    return active_valid ? &active : NULL;
}

/* Write one pixel at an already-computed byte address. */
static void store_at(uint8_t *p, uint32_t value)
{
    switch (active.bpp)
    {
    case 32:
        *(volatile uint32_t *)p = value;
        break;
    case 24:
        /* Little-endian: byte 0 is the low channel, byte 2 the high one. */
        p[0] = (uint8_t)value;
        p[1] = (uint8_t)(value >> 8);
        p[2] = (uint8_t)(value >> 16);
        break;
    case 16:
        *(volatile uint16_t *)p = (uint16_t)value;
        break;
    default:
        break;
    }
}

void fb_putpixel(uint32_t x, uint32_t y, uint32_t rgb)
{
    if (!active_valid || x >= active.width || y >= active.height)
        return;

    store_at((uint8_t *)(active.addr + fb_pixel_offset(&active, x, y)),
             fb_convert_color(&active, rgb));
}

void fb_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t rgb)
{
    if (!active_valid || w == 0 || h == 0)
        return;

    /* Clip against the screen; a fully off-screen rect draws nothing. */
    if (x >= active.width || y >= active.height)
        return;
    if (w > active.width - x)
        w = active.width - x;
    if (h > active.height - y)
        h = active.height - y;

    const uint32_t value = fb_convert_color(&active, rgb);
    const uint32_t stride = fb_bytes_per_pixel(active.bpp);

    for (uint32_t row = 0; row < h; row++)
    {
        /* The rect is clipped, so the row start is a valid pixel offset. */
        uint8_t *p = (uint8_t *)(active.addr +
                                fb_pixel_offset(&active, x, y + row));

        for (uint32_t col = 0; col < w; col++, p += stride)
            store_at(p, value);
    }
}

void fb_draw_char(uint32_t x, uint32_t y, char c, uint32_t rgb)
{
    if (!active_valid)
        return;

    const unsigned int ch = (unsigned char)c;
    if (ch >= 128)
        return;

    /* Convert once; a glyph has up to 64 ink pixels. */
    const uint32_t value = fb_convert_color(&active, rgb);

    for (uint32_t row = 0; row < FB_FONT_HEIGHT; row++)
    {
        const uint8_t bits = fb_font8x8[ch][row];

        for (uint32_t col = 0; col < FB_FONT_WIDTH; col++)
        {
            /* Bit 0 is the leftmost pixel (see font8x8.c). */
            if ((bits & (1u << col)) &&
                x + col < active.width && y + row < active.height)
            {
                store_at((uint8_t *)(active.addr +
                                     fb_pixel_offset(&active, x + col,
                                                     y + row)), value);
            }
        }
    }
}

void fb_draw_text(uint32_t x, uint32_t y, const char *s, uint32_t rgb)
{
    if (!active_valid || !s)
        return;

    uint32_t cx = x;

    for (; *s; s++)
    {
        if (*s == '\n')
        {
            cx = x;
            y += FB_FONT_HEIGHT;
            continue;
        }
        fb_draw_char(cx, y, *s, rgb);
        cx += FB_FONT_WIDTH;
    }
}

void fb_scroll(uint32_t rgb_background)
{
    if (!active_valid)
        return;

    const uint32_t band = FB_FONT_HEIGHT;

    if (band >= active.height)
        return;

    /*
     * Move the content up one text row.  Copying line by line, from the
     * top, keeps every write ahead of the read it could clobber (the
     * destination is always @band lines below the source), so a plain
     * memcpy per line is safe.  Each line is exactly pitch bytes, so the
     * padding inside a line is preserved.
     */
    for (uint32_t y = 0; y + band < active.height; y++)
    {
        memcpy((void *)(active.addr + (size_t)y * active.pitch),
               (void *)(active.addr + (size_t)(y + band) * active.pitch),
               active.pitch);
    }

    fb_fill_rect(0, active.height - band, active.width, band,
                 rgb_background);
}
