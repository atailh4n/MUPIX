// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include "disp_draw.h"

#include <font8x8.h>

/*
 * Pure drawing helpers (see disp_draw.h).  Everything goes through one
 * clipped pixel store, so a bad coordinate can never write outside the
 * mapped surface.
 */

/* Bytes per pixel, 0 for an unsupported depth. */
static uint32_t bytes_per_pixel(const disp_surface *s)
{
    if (!s || (s->bpp != 16 && s->bpp != 24 && s->bpp != 32))
        return 0;
    return s->bpp / 8;
}

static uint8_t *pixel_at(const disp_surface *s, int x, int y)
{
    const uint32_t bpp = bytes_per_pixel(s);

    if (!s || !s->pixels || bpp == 0)
        return 0;
    if (x < 0 || y < 0 || (uint32_t)x >= s->width || (uint32_t)y >= s->height)
        return 0;

    return s->pixels + (uint32_t)y * s->pitch + (uint32_t)x * bpp;
}

void disp_put_pixel(disp_surface *s, int x, int y, uint32_t rgb)
{
    uint8_t *p = pixel_at(s, x, y);

    if (!p)
        return;

    switch (s->bpp)
    {
    case 32:
        /* Little-endian XRGB: byte order B,G,R,X. */
        *(uint32_t *)p = rgb & 0x00FFFFFFu;
        break;
    case 24:
        p[0] = (uint8_t)(rgb & 0xFF);
        p[1] = (uint8_t)((rgb >> 8) & 0xFF);
        p[2] = (uint8_t)((rgb >> 16) & 0xFF);
        break;
    case 16:
    {
        const uint32_t r = (rgb >> 16) & 0xFF;
        const uint32_t g = (rgb >> 8) & 0xFF;
        const uint32_t b = rgb & 0xFF;
        *(uint16_t *)p = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) |
                                   (b >> 3));
        break;
    }
    default:
        break;
    }
}

uint32_t disp_get_pixel(const disp_surface *s, int x, int y)
{
    const uint8_t *p = pixel_at(s, x, y);

    if (!p)
        return 0;

    switch (s->bpp)
    {
    case 32:
        return *(const uint32_t *)p & 0x00FFFFFFu;
    case 24:
        return ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0];
    case 16:
    {
        const uint32_t v = *(const uint16_t *)p;
        const uint32_t r = (v >> 11) & 0x1F;
        const uint32_t g = (v >> 5) & 0x3F;
        const uint32_t b = v & 0x1F;

        /* Replicate the top bits so full-scale stays full-scale. */
        return (((r << 3) | (r >> 2)) << 16) |
               (((g << 2) | (g >> 4)) << 8) |
               ((b << 3) | (b >> 2));
    }
    default:
        return 0;
    }
}

void disp_fill_rect(disp_surface *s, int x, int y, int w, int h, uint32_t rgb)
{
    if (!s || w <= 0 || h <= 0)
        return;

    for (int row = 0; row < h; row++)
        for (int col = 0; col < w; col++)
            disp_put_pixel(s, x + col, y + row, rgb);
}

void disp_draw_char(disp_surface *s, int x, int y, char c, uint32_t fg,
                    uint32_t bg)
{
    const unsigned int ch = (unsigned char)c;

    for (int row = 0; row < 8; row++)
    {
        const uint8_t bits = ch < 128 ? fb_font8x8[ch][row] : 0;

        for (int col = 0; col < 8; col++)
            disp_put_pixel(s, x + col, y + row,
                           (bits & (1u << col)) ? fg : bg);
    }
}

void disp_draw_text(disp_surface *s, int x, int y, const char *text,
                    uint32_t fg, uint32_t bg)
{
    if (!text)
        return;

    for (; *text; text++, x += 8)
    {
        if (*text == '\n')
        {
            x -= 8;
            y += 8;
            continue;
        }
        disp_draw_char(s, x, y, *text, fg, bg);
    }
}

void disp_blit(disp_surface *dst, const disp_surface *src, int dx, int dy)
{
    if (!dst || !src)
        return;

    for (uint32_t row = 0; row < src->height; row++)
        for (uint32_t col = 0; col < src->width; col++)
            disp_put_pixel(dst, dx + (int)col, dy + (int)row,
                           disp_get_pixel(src, (int)col, (int)row));
}
