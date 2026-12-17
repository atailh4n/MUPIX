/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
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

/*
 * fb_console_detach - Stop drawing the kernel console on the framebuffer
 *
 * Called when userland (the display server) maps the framebuffer and takes
 * ownership of the pixels.  Pending damage is dropped and the flush hook is
 * cleared; the kernel log continues on serial (and VGA text on i386 when
 * there is no framebuffer at all).
 */
void fb_console_detach(void);

void fb_console_putc(char c);
void fb_console_puts(const char *s);
void fb_console_clear(void);

/*
 * Damage callback for virtual displays.
 *
 * A real framebuffer needs nothing: drawing changes the displayed memory.
 * A virtual one (virtio-gpu) only shows what the host is told changed, so
 * the driver installs a hook that receives the bounding box of the
 * damaged pixels.  The console calls it on every line break and from
 * fb_console_flush() (the idle loop calls that, so a pending partial
 * line still reaches the screen).
 */
void fb_console_set_flush_hook(void (*flush)(uint32_t x, uint32_t y,
                                            uint32_t w, uint32_t h));

/*
 * Hand the accumulated damage to the hook, if any.
 *
 * Safe to call from any context (it is also called from the idle loop and
 * the input path, which do not hold the generic console lock): the
 * console's own irqsave lock serializes the damage state, the cursor and
 * the hook with concurrent drawing.
 */
void fb_console_flush(void);

/* Columns and rows of the current text grid (0 when inactive). */
uint32_t fb_console_cols(void);
uint32_t fb_console_rows(void);

#endif /* KERNEL_FB_CONSOLE_H */
