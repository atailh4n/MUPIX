#ifndef KERNEL_FB_CONSOLE_H
#define KERNEL_FB_CONSOLE_H

#include <stdbool.h>
#include <stdint.h>

/**
 * Framebuffer text console (generic kernel side).
 *
 * A character-cell terminal drawn with the framebuffer primitives
 * (kernel/fb.h): an 8x8 font on a black background with the classic VGA
 * light-gray foreground.  It is the visual output path when a linear
 * framebuffer exists; the serial UART stays the authoritative log and is
 * written in parallel (arch console backend).
 *
 * Only the control characters a kernel log uses are interpreted:
 * '\n' (newline, returns to column 0), '\r' (carriage return),
 * '\b' (backspace, erases the previous cell) and '\t' (8-column tab).
 * Non-printable characters are drawn as blank cells.
 */

/* Colours are 0xRRGGBB, the framebuffer driver's canonical order. */
#define FB_CONSOLE_FG 0xD3D3D3u  /* VGA light gray */
#define FB_CONSOLE_BG 0x000000u   /* black */

/*
 * fb_console_init - Attach to the active framebuffer, if any
 *
 * Returns false when there is no usable framebuffer (the console then
 * stays inactive and every call is a no-op).  Clears the screen and
 * resets the cursor.
 */
bool fb_console_init(void);

/* True when the framebuffer console is drawing. */
bool fb_console_active(void);

void fb_console_putc(char c);
void fb_console_puts(const char *s);
void fb_console_clear(void);

/* Columns and rows of the current text grid (0 when inactive). */
uint32_t fb_console_cols(void);
uint32_t fb_console_rows(void);

#endif /* KERNEL_FB_CONSOLE_H */
