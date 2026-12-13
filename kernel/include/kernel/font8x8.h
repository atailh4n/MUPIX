#ifndef KERNEL_FONT8X8_H
#define KERNEL_FONT8X8_H

#include <stdint.h>

/*
 * Embedded 8x8 bitmap font, code points U+0000..U+007F (ASCII).
 *
 * Origin: the font8x8_basic table from Daniel Hepper's "font8x8" project
 * (https://github.com/dhepper/font8x8), public domain.  It derives from
 * Marcel Sondaar's public-domain 8x8 font and IBM's public-domain VGA
 * fonts.  Each glyph is 8 row bytes; bit 0 of a row is the leftmost pixel.
 *
 * The table itself lives in kernel/drivers/font8x8.c.
 */
extern const uint8_t fb_font8x8[128][8];

#endif /* KERNEL_FONT8X8_H */
