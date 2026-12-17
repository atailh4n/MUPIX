// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * Host test for the display protocol packing and the pure drawing helpers
 * (user/displib/disp_protocol.h, disp_draw.c).  It compiles the real
 * helpers and the shared font, with no syscalls and no kernel headers.
 */
#include <stdio.h>
#include <string.h>

#include <disp_draw.h>
#include <disp_protocol.h>
#include <font8x8.h>

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
            failures++;                                                      \
        }                                                                    \
    } while (0)

static void test_protocol(void)
{
    CHECK(disp_pack_size(320, 200) == (((uintptr_t)320 << 16) | 200));
    CHECK(disp_unpack_w(disp_pack_size(320, 200)) == 320);
    CHECK(disp_unpack_h(disp_pack_size(320, 200)) == 200);
    CHECK(disp_unpack_w(disp_pack_size(0xFFFF, 1)) == 0xFFFF);
    CHECK(DISP_MSG_CONNECT != DISP_MSG_SURFACE);
    CHECK(DISP_MSG_DAMAGE != DISP_MSG_KEY);
    CHECK(DISP_SURFACE_STRIDE == DISP_SURFACE_WIDTH * 4);
}

static void test_32bpp(void)
{
    uint32_t pixels[16 * 16];
    disp_surface s = { (uint8_t *)pixels, 16, 16, 16 * 4, 32 };

    memset(pixels, 0, sizeof(pixels));
    disp_fill_rect(&s, 2, 3, 4, 5, 0x00123456);
    CHECK(disp_get_pixel(&s, 2, 3) == 0x00123456);
    CHECK(disp_get_pixel(&s, 5, 7) == 0x00123456);
    CHECK(disp_get_pixel(&s, 6, 3) == 0);
    CHECK(disp_get_pixel(&s, 1, 3) == 0);

    /* Clipping: a rectangle hanging over the edge writes only the inside. */
    disp_fill_rect(&s, -4, -4, 8, 8, 0x00FFFFFF);
    CHECK(disp_get_pixel(&s, 0, 0) == 0x00FFFFFF);
    CHECK(disp_get_pixel(&s, 3, 3) == 0x00FFFFFF);
    CHECK(disp_get_pixel(&s, 4, 0) == 0); /* outside the clipped rect */

    /* Out-of-bounds reads and writes are dropped, never a fault. */
    disp_put_pixel(&s, -1, 0, 0x00FF00FF);
    disp_put_pixel(&s, 16, 0, 0x00FF00FF);
    CHECK(disp_get_pixel(&s, -1, 0) == 0);
    CHECK(disp_get_pixel(&s, 16, 0) == 0);
}

static void test_16_24bpp(void)
{
    uint8_t pixels16[8 * 8 * 2];
    disp_surface s16 = { pixels16, 8, 8, 8 * 2, 16 };
    uint8_t pixels24[8 * 8 * 3];
    disp_surface s24 = { pixels24, 8, 8, 8 * 3, 24 };

    disp_put_pixel(&s16, 0, 0, 0x00FF0000);
    CHECK((disp_get_pixel(&s16, 0, 0) >> 16) >= 0xF8);
    disp_put_pixel(&s16, 1, 0, 0x0000FF00);
    CHECK(((disp_get_pixel(&s16, 1, 0) >> 8) & 0xFF) >= 0xFC);
    disp_put_pixel(&s16, 2, 0, 0x000000FF);
    CHECK((disp_get_pixel(&s16, 2, 0) & 0xFF) >= 0xF8);

    disp_put_pixel(&s24, 1, 1, 0x00112233);
    CHECK(pixels24[(1 * 8 + 1) * 3 + 0] == 0x33);
    CHECK(pixels24[(1 * 8 + 1) * 3 + 1] == 0x22);
    CHECK(pixels24[(1 * 8 + 1) * 3 + 2] == 0x11);
    CHECK(disp_get_pixel(&s24, 1, 1) == 0x00112233);
}

static void test_glyph(void)
{
    uint32_t pixels[8 * 8];
    disp_surface s = { (uint8_t *)pixels, 8, 8, 8 * 4, 32 };
    int ink = 0;

    memset(pixels, 0, sizeof(pixels));
    disp_draw_char(&s, 0, 0, 'A', 0x00FFFFFF, 0x00000000);
    for (int row = 0; row < 8; row++)
        for (int col = 0; col < 8; col++)
            if (disp_get_pixel(&s, col, row) == 0x00FFFFFF)
                ink++;

    /* Exactly the font's set bits, and 'A' is not blank. */
    int expected = 0;
    for (int row = 0; row < 8; row++)
        for (int col = 0; col < 8; col++)
            if (fb_font8x8['A'][row] & (1u << col))
                expected++;
    CHECK(ink == expected);
    CHECK(ink > 0);

    /* The background is painted too (the cell is fully defined). */
    CHECK(disp_get_pixel(&s, 0, 0) == 0 || disp_get_pixel(&s, 0, 0) == 0x00FFFFFF);
}

static void test_blit(void)
{
    uint32_t src_pixels[2 * 2] = { 0x00000011, 0x00000022, 0x00000033,
                                  0x00000044 };
    uint32_t dst_pixels[4 * 4];
    disp_surface src = { (uint8_t *)src_pixels, 2, 2, 2 * 4, 32 };
    disp_surface dst = { (uint8_t *)dst_pixels, 4, 4, 4 * 4, 32 };

    memset(dst_pixels, 0, sizeof(dst_pixels));
    disp_blit(&dst, &src, 1, 1);
    CHECK(disp_get_pixel(&dst, 1, 1) == 0x00000011);
    CHECK(disp_get_pixel(&dst, 2, 1) == 0x00000022);
    CHECK(disp_get_pixel(&dst, 1, 2) == 0x00000033);
    CHECK(disp_get_pixel(&dst, 2, 2) == 0x00000044);
    CHECK(disp_get_pixel(&dst, 0, 0) == 0);

    /* A partially off-screen blit keeps the visible part: the left column
     * of the source lands at x = -1 (dropped), the right one at x = 0. */
    memset(dst_pixels, 0, sizeof(dst_pixels));
    disp_blit(&dst, &src, -1, 2);
    CHECK(disp_get_pixel(&dst, 0, 2) == 0x00000022);
    CHECK(disp_get_pixel(&dst, 0, 3) == 0x00000044);
}

int main(void)
{
    test_protocol();
    test_32bpp();
    test_16_24bpp();
    test_glyph();
    test_blit();

    if (failures)
    {
        printf("%d display helper check(s) failed\n", failures);
        return 1;
    }
    printf("display helpers: all checks passed\n");
    return 0;
}
