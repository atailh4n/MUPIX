#include <kernel/fb_console.h>
#include <kernel/fb.h>

/*
 * Framebuffer text console (see kernel/fb_console.h).
 *
 * The cursor is a character cell (col, row); the pixel position is
 * derived from the 8x8 font, so a mode change only changes the grid
 * size.  Scrolling is the driver's fb_scroll(), which shifts whole pixel
 * lines and therefore keeps the pitch intact.
 *
 * The console is a pure output sink: it never blocks, never reads input
 * and holds no lock of its own.  The generic console (kernel/console/
 * console.c) already serializes every call with its spinlock, so the
 * framebuffer path runs under that lock exactly like the VGA text path.
 */

static bool active;
static uint32_t cols;
static uint32_t rows;
static uint32_t cursor_col;
static uint32_t cursor_row;

bool fb_console_init(void)
{
    const struct fb_info *fb = fb_active();

    active = false;
    cursor_col = 0;
    cursor_row = 0;
    cols = 0;
    rows = 0;

    if (!fb)
        return false;

    cols = fb->width / FB_FONT_WIDTH;
    rows = fb->height / FB_FONT_HEIGHT;
    if (cols == 0 || rows == 0)
        return false;

    active = true;
    fb_console_clear();
    return true;
}

bool fb_console_active(void)
{
    return active;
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
    if (!active)
        return;

    const struct fb_info *fb = fb_active();
    if (!fb)
    {
        active = false;
        return;
    }

    fb_fill_rect(0, 0, fb->width, fb->height, FB_CONSOLE_BG);
    cursor_col = 0;
    cursor_row = 0;
}

/* Move to the next line, scrolling when the last one is full. */
static void newline(void)
{
    cursor_col = 0;

    if (cursor_row + 1 < rows)
    {
        cursor_row++;
        return;
    }

    fb_scroll(FB_CONSOLE_BG);
}

void fb_console_putc(char c)
{
    if (!active)
        return;

    switch (c)
    {
    case '\n':
        newline();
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
        return;
    case '\t':
        do
        {
            fb_console_putc(' ');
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

    cursor_col++;
    if (cursor_col >= cols)
        newline();
}

void fb_console_puts(const char *s)
{
    if (!active || !s)
        return;

    for (; *s; s++)
        fb_console_putc(*s);
}
