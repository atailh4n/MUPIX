// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/fb_console.h>
#include <kernel/fb.h>

#include <arch/spinlock.h>

/*
 * Framebuffer text console (see kernel/fb_console.h).
 *
 * The cursor is a character cell (col, row); the pixel position is
 * derived from the 8x8 font, so a mode change only changes the grid
 * size.  Scrolling is the driver's fb_scroll(), which shifts whole pixel
 * lines and therefore keeps the pitch intact.
 *
 * The console is a pure output sink: it never blocks and never reads
 * input.  The generic console (kernel/console/console.c) serializes
 * complete-line writes with its own spinlock, but fb_console_flush() is
 * also called from the input path and the idle loops, which do NOT hold
 * that lock.  The damage rectangle and the cursor are therefore protected
 * by the console's own lock: drawing, scrolling and handing the damage to
 * the flush hook are one atomic step, so a concurrent flush can never
 * clear damage that was added while its (slow) GPU transfer was in flight.
 */
static spinlock_t fb_lock = SPINLOCK_INIT;

static bool active;
static uint32_t cols;
static uint32_t rows;
static uint32_t cursor_col;
static uint32_t cursor_row;

/*
 * Damage tracking.  A real framebuffer needs no help - the pixels are the
 * display - but a virtual one (virtio-gpu) only shows what the host is told
 * changed.  The driver installs a flush callback; the console accumulates
 * the bounding box of every touched cell and hands it over on line breaks
 * (or when the idle loop calls fb_console_flush()).
 */
static void (*flush_hook)(uint32_t x, uint32_t y, uint32_t w, uint32_t h);
static bool dirty;
static uint32_t dirty_x0, dirty_y0, dirty_x1, dirty_y1;

void fb_console_set_flush_hook(void (*flush)(uint32_t x, uint32_t y,
                                            uint32_t w, uint32_t h))
{
    uint32_t flags;

    spin_lock_irqsave(&fb_lock, &flags);
    flush_hook = flush;
    spin_unlock_irqrestore(&fb_lock, flags);
}

/* Grow the dirty rectangle by one region.  Caller holds fb_lock. */
static void damage(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    if (!flush_hook || w == 0 || h == 0)
        return;

    if (!dirty)
    {
        dirty_x0 = x;
        dirty_y0 = y;
        dirty_x1 = x + w;
        dirty_y1 = y + h;
        dirty = true;
        return;
    }

    if (x < dirty_x0)
        dirty_x0 = x;
    if (y < dirty_y0)
        dirty_y0 = y;
    if (x + w > dirty_x1)
        dirty_x1 = x + w;
    if (y + h > dirty_y1)
        dirty_y1 = y + h;
}

/*
 * Hand the accumulated damage over.  Caller holds fb_lock: the hook runs
 * while the lock is held so that a concurrent draw cannot dirty pixels
 * that this flush has already accounted for, and so that two flushes
 * cannot reorder their transfers.
 */
static void flush_locked(void)
{
    if (!dirty)
        return;

    if (flush_hook)
        flush_hook(dirty_x0, dirty_y0, dirty_x1 - dirty_x0,
                   dirty_y1 - dirty_y0);
    dirty = false;
}

void fb_console_flush(void)
{
    uint32_t flags;

    spin_lock_irqsave(&fb_lock, &flags);
    flush_locked();
    spin_unlock_irqrestore(&fb_lock, flags);
}


bool fb_console_init(void)
{
    const struct fb_info *fb = fb_active();
    uint32_t flags;

    spin_lock_irqsave(&fb_lock, &flags);
    active = false;
    cursor_col = 0;
    cursor_row = 0;
    cols = 0;
    rows = 0;

    if (fb)
    {
        cols = fb->width / FB_FONT_WIDTH;
        rows = fb->height / FB_FONT_HEIGHT;
        if (cols != 0 && rows != 0)
            active = true;
    }
    spin_unlock_irqrestore(&fb_lock, flags);

    if (!active)
        return false;

    fb_console_clear();
    return true;
}

bool fb_console_active(void)
{
    return active;
}

void fb_console_detach(void)
{
    uint32_t flags;

    spin_lock_irqsave(&fb_lock, &flags);
    active = false;
    dirty = false;
    flush_hook = NULL;
    spin_unlock_irqrestore(&fb_lock, flags);
}

uint32_t fb_console_cols(void)
{
    return cols;
}

uint32_t fb_console_rows(void)
{
    return rows;
}

void fb_console_clear(void)
{
    uint32_t flags;

    spin_lock_irqsave(&fb_lock, &flags);

    if (!active)
    {
        spin_unlock_irqrestore(&fb_lock, flags);
        return;
    }

    const struct fb_info *fb = fb_active();
    if (!fb)
    {
        active = false;
        spin_unlock_irqrestore(&fb_lock, flags);
        return;
    }

    fb_fill_rect(0, 0, fb->width, fb->height, FB_CONSOLE_BG);
    cursor_col = 0;
    cursor_row = 0;
    damage(0, 0, fb->width, fb->height);
    flush_locked();

    spin_unlock_irqrestore(&fb_lock, flags);
}

/* Move to the next line, scrolling when the last one is full.  Caller
 * holds fb_lock. */
static void newline_locked(void)
{
    cursor_col = 0;

    if (cursor_row + 1 < rows)
    {
        cursor_row++;
    }
    else
    {
        fb_scroll(FB_CONSOLE_BG);

        /* Every line moved: the whole screen is damaged. */
        const struct fb_info *fb = fb_active();
        if (fb)
            damage(0, 0, fb->width, fb->height);
    }

    flush_locked();
}

/* Caller holds fb_lock. */
static void putc_locked(char c)
{
    if (!active)
        return;

    switch (c)
    {
    case '\n':
        newline_locked();
        return;
    case '\r':
        cursor_col = 0;
        return;
    case '\b':
        if (cursor_col > 0)
            cursor_col--;
        else if (cursor_row > 0)
        {
            cursor_row--;
            cursor_col = cols - 1;
        }
        fb_fill_rect(cursor_col * FB_FONT_WIDTH, cursor_row * FB_FONT_HEIGHT,
                     FB_FONT_WIDTH, FB_FONT_HEIGHT, FB_CONSOLE_BG);
        damage(cursor_col * FB_FONT_WIDTH, cursor_row * FB_FONT_HEIGHT,
               FB_FONT_WIDTH, FB_FONT_HEIGHT);
        return;
    case '\t':
        do
        {
            putc_locked(' ');
        } while (cursor_col % 8 != 0);
        return;
    default:
        break;
    }

    /* One cell: clear it, then paint the ink pixels on top. */
    fb_fill_rect(cursor_col * FB_FONT_WIDTH, cursor_row * FB_FONT_HEIGHT,
                 FB_FONT_WIDTH, FB_FONT_HEIGHT, FB_CONSOLE_BG);
    fb_draw_char(cursor_col * FB_FONT_WIDTH, cursor_row * FB_FONT_HEIGHT, c,
                 FB_CONSOLE_FG);
    damage(cursor_col * FB_FONT_WIDTH, cursor_row * FB_FONT_HEIGHT,
           FB_FONT_WIDTH, FB_FONT_HEIGHT);

    cursor_col++;
    if (cursor_col >= cols)
        newline_locked();
}

void fb_console_putc(char c)
{
    uint32_t flags;

    spin_lock_irqsave(&fb_lock, &flags);
    putc_locked(c);
    spin_unlock_irqrestore(&fb_lock, flags);
}

void fb_console_puts(const char *s)
{
    if (!active || !s)
        return;

    for (; *s; s++)
        fb_console_putc(*s);
}
