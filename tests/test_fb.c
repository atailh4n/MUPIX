// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * Host test for the pure framebuffer helpers (kernel/include/kernel/fb.h,
 * implemented in kernel/drivers/fb.c).
 *
 * It compiles the real fb.c and checks the two functions that decide where
 * a pixel goes and what colour it becomes, without ever touching video
 * memory: fb_pixel_offset() (pitch handling + clipping) and
 * fb_convert_color() (channel scaling into arbitrary bit positions).
 */
#include <stdio.h>
#include <string.h>
#include <kernel/fb.h>

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
            failures++;                                                      \
        }                                                                    \
    } while (0)

/* A conventional 32-bpp descriptor: xRGB8888, bytes B,G,R,X. */
static struct fb_info make_fb32(void)
{
    struct fb_info fb;
    memset(&fb, 0, sizeof(fb));
    fb.addr = 0x1000;
    fb.width = 640;
    fb.height = 480;
    fb.pitch = 640 * 4;
    fb.bpp = 32;
    fb.red_pos = 16; fb.red_mask = 8;
    fb.green_pos = 8; fb.green_mask = 8;
    fb.blue_pos = 0; fb.blue_mask = 8;
    return fb;
}

static void test_bytes_per_pixel(void)
{
    CHECK(fb_bytes_per_pixel(32) == 4);
    CHECK(fb_bytes_per_pixel(24) == 3);
    CHECK(fb_bytes_per_pixel(16) == 2);
    CHECK(fb_bytes_per_pixel(8) == 1);
    CHECK(fb_bytes_per_pixel(0) == 0);
}

static void test_pixel_offset(void)
{
    struct fb_info fb = make_fb32();

    CHECK(fb_pixel_offset(&fb, 0, 0) == 0);
    CHECK(fb_pixel_offset(&fb, 1, 0) == 4);
    CHECK(fb_pixel_offset(&fb, 0, 1) == fb.pitch);
    CHECK(fb_pixel_offset(&fb, 639, 479) ==
          (size_t)479 * fb.pitch + 639 * 4);

    /* Clipping: the last valid column/row is in, one past is out. */
    CHECK(fb_pixel_offset(&fb, 640, 0) == (size_t)-1);
    CHECK(fb_pixel_offset(&fb, 0, 480) == (size_t)-1);
    CHECK(fb_pixel_offset(&fb, 0xFFFFFFFFu, 0) == (size_t)-1);

    /* Pitch with padding: the offset follows pitch, not width * bpp/8. */
    fb.pitch = 640 * 4 + 64;
    CHECK(fb_pixel_offset(&fb, 0, 2) == 2 * fb.pitch);

    /* An unusable descriptor has no pixels. */
    fb.width = 0;
    CHECK(fb_pixel_offset(&fb, 0, 0) == (size_t)-1);

    /* 24 bpp: three bytes per pixel. */
    fb = make_fb32();
    fb.bpp = 24;
    fb.pitch = fb.width * 3;
    CHECK(fb_pixel_offset(&fb, 3, 1) == fb.pitch + 9);
}

static void test_convert_color(void)
{
    struct fb_info fb = make_fb32();

    /* Exact 8-bit channels map one to one at their positions. */
    CHECK(fb_convert_color(&fb, 0x000000) == 0x000000);
    CHECK(fb_convert_color(&fb, 0xFF0000) == 0xFF0000);
    CHECK(fb_convert_color(&fb, 0x00FF00) == 0x00FF00);
    CHECK(fb_convert_color(&fb, 0x0000FF) == 0x0000FF);
    CHECK(fb_convert_color(&fb, 0xFFFFFF) == 0xFFFFFF);
    CHECK(fb_convert_color(&fb, 0xD3D3D3) == 0xD3D3D3);

    /* RGB565 at 16 bpp: 5/6/5 fields, white stays all ones. */
    fb.bpp = 16;
    fb.red_pos = 11; fb.red_mask = 5;
    fb.green_pos = 5; fb.green_mask = 6;
    fb.blue_pos = 0; fb.blue_mask = 5;

    CHECK(fb_convert_color(&fb, 0xFFFFFF) == 0xFFFF);
    CHECK(fb_convert_color(&fb, 0xFF0000) == (0x1F << 11));
    CHECK(fb_convert_color(&fb, 0x00FF00) == (0x3F << 5));
    CHECK(fb_convert_color(&fb, 0x0000FF) == 0x1F);
    CHECK(fb_convert_color(&fb, 0x000000) == 0);

    /* A 5-bit field expands 8-bit values by replicating the top bits:
     * 0x80 is half scale and becomes the middle value 0x10. */
    CHECK((fb_convert_color(&fb, 0x800000) >> 11) == 0x10);

    /* Field order is honoured, not assumed: swap red and blue. */
    fb.bpp = 32;
    fb.red_pos = 0; fb.red_mask = 8;
    fb.green_pos = 8; fb.green_mask = 8;
    fb.blue_pos = 16; fb.blue_mask = 8;
    CHECK(fb_convert_color(&fb, 0xFF0000) == 0x0000FF);

    /* A missing channel contributes nothing. */
    fb.red_mask = 0;
    CHECK((fb_convert_color(&fb, 0xFF0000) & 0xFF) == 0);
}

static void test_valid(void)
{
    struct fb_info fb = make_fb32();

    CHECK(fb_valid(&fb));
    CHECK(!fb_valid(NULL));

    fb.addr = 0;
    CHECK(!fb_valid(&fb));

    fb = make_fb32();
    fb.bpp = 8; /* unsupported depth */
    CHECK(!fb_valid(&fb));

    fb = make_fb32();
    fb.pitch = fb.width * 4 - 4; /* cannot hold one line */
    CHECK(!fb_valid(&fb));
}

int main(void)
{
    test_bytes_per_pixel();
    test_pixel_offset();
    test_convert_color();
    test_valid();

    if (failures) {
        printf("fb helpers: %d failure(s)\n", failures);
        return 1;
    }
    printf("fb helpers: all checks passed\n");
    return 0;
}
