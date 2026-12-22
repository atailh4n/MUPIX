// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * libtty/vt.c - output processing and the ANSI/VT100 screen model (T3).
 *
 * tty_write() runs every byte through OPOST first (tty_opost_byte), then
 * hands the resulting stream to tty_vt_feed(): a CSI/OSC state machine
 * updates the rows x cols cell matrix, the cursor and the current SGR
 * pen.  The same bytes still go to the device sink, so the serial console
 * can forward them to a host terminal that interprets them again while
 * dispsrv draws the model directly.
 *
 * The parser never prints its own bytes: unknown or malformed CSI/OSC
 * sequences are consumed, and an incomplete sequence at the end of a
 * write stays pending until more bytes arrive.  Only the C0 controls
 * \n \r \b \t BEL are executed directly; the other C0 bytes and DEL are
 * ignored.
 */
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "internal.h"

/* Parser states (stored in tty_t.parse_state). */
enum
{
    VT_GROUND = 0,
    VT_ESC,
    VT_ESC_INTER,
    VT_CSI,
    VT_OSC,
    VT_OSC_ESC,
};

/* libc's <stdint.h> does not define SIZE_MAX. */
#define VT_SIZE_MAX ((size_t)-1)

/* ------------------------------------------------------------------ */
/* Screen matrix                                                       */

static void fill_cells(tty_cell_t *cells, size_t n, uint16_t attr)
{
    size_t i;

    for (i = 0; i < n; i++)
    {
        cells[i].ch = ' ';
        cells[i].attr = attr;
    }
}

/* Allocate a @rows x @cols blank matrix; NULL on overflow or OOM. */
static tty_cell_t *cells_alloc(unsigned rows, unsigned cols)
{
    size_t      count;
    tty_cell_t *cells;

    if (!rows || !cols)
        return NULL;
    if ((size_t)rows > VT_SIZE_MAX / (size_t)cols)
        return NULL;
    count = (size_t)rows * cols;
    if (count > VT_SIZE_MAX / sizeof *cells)
        return NULL;
    cells = malloc(count * sizeof *cells);
    if (!cells)
        return NULL;
    fill_cells(cells, count, 0);
    return cells;
}

/* Create the screen model of a fresh terminal. */
int tty_screen_init(tty_screen_t *s, unsigned rows, unsigned cols)
{
    tty_cell_t *cells;

    if (!s || !rows || !cols)
        return -EINVAL;
    cells = cells_alloc(rows, cols);
    if (!cells)
        return -ENOMEM;
    memset(s, 0, sizeof *s);
    s->cells = cells;
    s->rows = rows;
    s->cols = cols;
    s->cursor_visible = 1;
    return 0;
}

/* Resize the matrix, keeping the top-left overlap and clamping the
 * cursor and the saved position.  On failure nothing changes. */
int tty_screen_resize(tty_screen_t *s, unsigned rows, unsigned cols)
{
    tty_cell_t *cells;
    unsigned    r;
    unsigned    copy_rows;
    unsigned    copy_cols;

    if (!s || !rows || !cols)
        return -EINVAL;
    if (rows == s->rows && cols == s->cols)
        return 0;

    cells = cells_alloc(rows, cols);
    if (!cells)
        return -ENOMEM;

    copy_rows = rows < s->rows ? rows : s->rows;
    copy_cols = cols < s->cols ? cols : s->cols;
    for (r = 0; r < copy_rows; r++)
        memcpy(&cells[(size_t)r * cols], &s->cells[(size_t)r * s->cols],
               (size_t)copy_cols * sizeof *cells);

    free(s->cells);
    s->cells = cells;
    s->rows = rows;
    s->cols = cols;
    if (s->row >= rows)
        s->row = rows - 1;
    if (s->col >= cols)
        s->col = cols - 1;
    if (s->saved_row >= rows)
        s->saved_row = rows - 1;
    if (s->saved_col >= cols)
        s->saved_col = cols - 1;
    s->wrap_pending = 0;
    return 0;
}

/* Release the matrix (the terminal object itself stays owned by the
 * caller). */
void tty_screen_free(tty_screen_t *s)
{
    if (!s)
        return;
    free(s->cells);
    s->cells = NULL;
    s->rows = 0;
    s->cols = 0;
}

/* Move every row up by one and blank the last row: full-screen scroll,
 * there is no scroll region in this model. */
static void scroll_up(tty_screen_t *s)
{
    unsigned r;

    for (r = 0; r + 1 < s->rows; r++)
        memcpy(&s->cells[(size_t)r * s->cols],
               &s->cells[(size_t)(r + 1) * s->cols],
               (size_t)s->cols * sizeof *s->cells);
    fill_cells(&s->cells[(size_t)(s->rows - 1) * s->cols], s->cols, 0);
}

/* Line feed: down one row, scrolling at the bottom.  The column is left
 * alone (that is what CR is for, and ONLCR emits one). */
static void linefeed(tty_screen_t *s)
{
    if (s->row + 1 < s->rows)
        s->row++;
    else
        scroll_up(s);
    s->wrap_pending = 0;
}

/* Write one printable byte at the cursor, honoring deferred wrap. */
static void put_char(tty_screen_t *s, unsigned char c)
{
    tty_cell_t *cell;

    if (s->wrap_pending)
    {
        linefeed(s);
        s->col = 0;
    }
    cell = &s->cells[(size_t)s->row * s->cols + s->col];
    cell->ch = c;
    cell->attr = s->attr;
    if (s->col + 1 < s->cols)
        s->col++;
    else
        s->wrap_pending = 1;
}

/* Blank @count cells starting at @first, with the default attributes. */
static void erase_cells(tty_screen_t *s, unsigned first, unsigned count)
{
    unsigned i;

    for (i = 0; i < count; i++)
    {
        s->cells[first + i].ch = ' ';
        s->cells[first + i].attr = 0;
    }
}

/* ED: erase in display. */
static void erase_display(tty_screen_t *s, unsigned mode)
{
    const unsigned cur = s->row * s->cols + s->col;
    const unsigned total = s->rows * s->cols;

    switch (mode)
    {
    case 0: /* cursor to the end */
        erase_cells(s, cur, total - cur);
        break;
    case 1: /* start to the cursor, inclusive */
        erase_cells(s, 0, cur + 1);
        break;
    case 2: /* everything; the cursor does not move */
        erase_cells(s, 0, total);
        break;
    default:
        break;
    }
}

/* EL: erase in line. */
static void erase_line(tty_screen_t *s, unsigned mode)
{
    const unsigned start = s->row * s->cols;
    const unsigned cur = start + s->col;

    switch (mode)
    {
    case 0:
        erase_cells(s, cur, s->cols - s->col);
        break;
    case 1:
        erase_cells(s, start, s->col + 1);
        break;
    case 2:
        erase_cells(s, start, s->cols);
        break;
    default:
        break;
    }
}

/* Absolute cursor position, clamped to the screen. */
static void cursor_to(tty_screen_t *s, unsigned row, unsigned col)
{
    s->row = row < s->rows ? row : s->rows - 1;
    s->col = col < s->cols ? col : s->cols - 1;
    s->wrap_pending = 0;
}

/* Relative cursor movement for CSI A-F. */
static void cursor_move(tty_screen_t *s, unsigned char final, unsigned n)
{
    if (!n)
        n = 1;

    switch (final)
    {
    case 'A': /* up */
        s->row = s->row >= n ? s->row - n : 0;
        break;
    case 'B': /* down */
        s->row = s->rows - 1 - s->row < n ? s->rows - 1 : s->row + n;
        break;
    case 'C': /* forward */
        s->col = s->cols - 1 - s->col < n ? s->cols - 1 : s->col + n;
        break;
    case 'D': /* back */
        s->col = s->col >= n ? s->col - n : 0;
        break;
    case 'E': /* next line */
        s->row = s->rows - 1 - s->row < n ? s->rows - 1 : s->row + n;
        s->col = 0;
        break;
    case 'F': /* previous line */
        s->row = s->row >= n ? s->row - n : 0;
        s->col = 0;
        break;
    default: /* 'G': absolute column */
        s->col = n - 1 < s->cols ? n - 1 : s->cols - 1;
        break;
    }
    s->wrap_pending = 0;
}

/* ------------------------------------------------------------------ */
/* SGR                                                                 */

static void sgr_color(tty_screen_t *s, int background, unsigned color,
                      int set)
{
    const unsigned shift = background ? TTY_ATTR_BG_SHIFT : TTY_ATTR_FG_SHIFT;
    const unsigned mask = background ? TTY_ATTR_BG_MASK : TTY_ATTR_FG_MASK;

    s->attr &= (uint16_t)~mask;
    if (set)
        s->attr |= (uint16_t)((TTY_ATTR_COLOR(color) << shift) & mask);
}

/* Apply one SGR parameter.  Bold, underline, reverse and the 8/16 ANSI
   colors are modeled; everything else is consumed and ignored. */
static void sgr_param(tty_screen_t *s, unsigned p)
{
    if (p == 0)
        s->attr = 0;
    else if (p == 1)
        s->attr |= TTY_ATTR_BOLD;
    else if (p == 4)
        s->attr |= TTY_ATTR_UNDERLINE;
    else if (p == 7)
        s->attr |= TTY_ATTR_REVERSE;
    else if (p == 22)
        s->attr &= (uint16_t)~TTY_ATTR_BOLD;
    else if (p == 24)
        s->attr &= (uint16_t)~TTY_ATTR_UNDERLINE;
    else if (p == 27)
        s->attr &= (uint16_t)~TTY_ATTR_REVERSE;
    else if (p >= 30 && p <= 37)
        sgr_color(s, 0, p - 30, 1);
    else if (p == 39)
        sgr_color(s, 0, 0, 0);
    else if (p >= 40 && p <= 47)
        sgr_color(s, 1, p - 40, 1);
    else if (p == 49)
        sgr_color(s, 1, 0, 0);
    else if (p >= 90 && p <= 97)
        sgr_color(s, 0, 8 + p - 90, 1);
    else if (p >= 100 && p <= 107)
        sgr_color(s, 1, 8 + p - 100, 1);
}

/* Apply a whole SGR parameter list.  Extended colors (38/48;5;n or
 * 38/48;2;r;g;b) are unsupported, but their arguments are skipped so they
 * cannot be misread as separate codes. */
static void sgr_apply(tty_screen_t *s, const unsigned short *params,
                      unsigned n)
{
    unsigned i;

    for (i = 0; i < n; i++)
    {
        const unsigned p = params[i];

        if (p == 38 || p == 48)
        {
            if (i + 1 < n && params[i + 1] == 5)
                i += 2;
            else if (i + 1 < n && params[i + 1] == 2)
                i += 4;
            continue;
        }
        sgr_param(s, p);
    }
}

/* ------------------------------------------------------------------ */
/* CSI/OSC parser                                                      */

/* Parameter @i with @dflt for a missing or zero value. */
static unsigned vt_param(const tty_t *t, unsigned i, unsigned dflt)
{
    if (i >= t->parse_params_n)
        return dflt;
    return t->parse_params[i] ? t->parse_params[i] : dflt;
}

/* Parameter @i exactly as written (0 when missing). */
static unsigned vt_raw(const tty_t *t, unsigned i)
{
    return i < t->parse_params_n ? t->parse_params[i] : 0;
}

static void vt_csi_begin(tty_t *t)
{
    t->parse_state = VT_CSI;
    t->parse_params_n = 1;
    t->parse_params[0] = 0;
    t->parse_cur = 0;
    t->parse_param_digits = 0;
    t->parse_private = 0;
    t->parse_inter = 0;
    t->parse_overflow = 0;
}

/* Execute a C0 control found anywhere in the stream.  Returns non-zero
 * when @c was a control (and is therefore consumed). */
static int vt_control(tty_t *t, unsigned char c)
{
    tty_screen_t *s = &t->screen;

    switch (c)
    {
    case '\n':
        linefeed(s);
        return 1;
    case '\r':
        s->col = 0;
        s->wrap_pending = 0;
        return 1;
    case '\b':
        if (s->col)
            s->col--;
        s->wrap_pending = 0;
        return 1;
    case '\t':
        s->col = (s->col / 8 + 1) * 8;
        if (s->col >= s->cols)
            s->col = s->cols - 1;
        s->wrap_pending = 0;
        return 1;
    case 0x07: /* BEL: the model has nothing to ring */
        return 1;
    default:
        return c < 0x20 || c == 0x7f;
    }
}

static void vt_begin_esc(tty_t *t)
{
    t->parse_state = VT_ESC;
}

static void vt_param_digit(tty_t *t, unsigned char c)
{
    unsigned v = t->parse_cur * 10u + (unsigned)(c - '0');

    t->parse_cur = v > 65535u ? 65535u : v;
    t->parse_param_digits = 1;
}

static void vt_param_next(tty_t *t)
{
    t->parse_params[t->parse_params_n - 1] = (unsigned short)t->parse_cur;
    t->parse_cur = 0;
    t->parse_param_digits = 0;
    if (t->parse_params_n < TTY_CSI_PARAMS_MAX)
        t->parse_params[t->parse_params_n++] = 0;
    else
        t->parse_overflow = 1;
}

static void vt_param_flush(tty_t *t)
{
    t->parse_params[t->parse_params_n - 1] = (unsigned short)t->parse_cur;
}

/* Execute a complete CSI sequence.  Unknown finals, private markers and
 * intermediates are consumed without touching the screen. */
static void vt_csi_dispatch(tty_t *t, unsigned char final)
{
    tty_screen_t *s = &t->screen;
    unsigned      p0;
    unsigned      p1;

    if (t->parse_overflow || t->parse_inter)
        return;
    /* Only DEC private modes (CSI ? ... h/l) are supported; any other
     * private marker makes the sequence unknown. */
    if (t->parse_private)
    {
        if (t->parse_private != '?')
            return;
        if (final != 'h' && final != 'l')
            return;
    }

    p0 = vt_param(t, 0, 1);
    p1 = vt_param(t, 1, 1);

    switch (final)
    {
    case 'A':
    case 'B':
    case 'C':
    case 'D':
    case 'E':
    case 'F':
    case 'G':
        cursor_move(s, final, vt_param(t, 0, 1));
        break;
    case 'H':
    case 'f':
        cursor_to(s, p0 - 1, p1 - 1);
        break;
    case 'J':
        erase_display(s, vt_raw(t, 0));
        break;
    case 'K':
        erase_line(s, vt_raw(t, 0));
        break;
    case 'm':
        sgr_apply(s, t->parse_params, t->parse_params_n);
        break;
    case 's':
        s->saved_row = s->row;
        s->saved_col = s->col;
        s->saved_attr = s->attr;
        break;
    case 'u':
        cursor_to(s, s->saved_row, s->saved_col);
        s->attr = s->saved_attr;
        break;
    case 'h':
    case 'l':
        if (t->parse_private == '?' && vt_raw(t, 0) == 25)
            s->cursor_visible = final == 'h';
        break;
    default:
        break; /* unknown final: consumed, never printed */
    }
}

static void vt_ground(tty_t *t, unsigned char c)
{
    if (c == 0x1b)
    {
        vt_begin_esc(t);
        return;
    }
    if (vt_control(t, c))
        return;
    put_char(&t->screen, c);
}

static void vt_esc(tty_t *t, unsigned char c)
{
    switch (c)
    {
    case '[':
        vt_csi_begin(t);
        return;
    case ']':
        t->parse_state = VT_OSC;
        return;
    case 0x1b: /* ESC ESC: still an escape */
        return;
    case 0x18: /* CAN */
    case 0x1a: /* SUB */
        t->parse_state = VT_GROUND;
        return;
    default:
        break;
    }

    if (c >= 0x20 && c <= 0x2f)
    {
        t->parse_state = VT_ESC_INTER; /* e.g. ESC ( B charset select */
        return;
    }
    if (c >= 0x30 && c <= 0x7e)
    {
        t->parse_state = VT_GROUND; /* two-byte escape: consumed */
        return;
    }
    /* A control byte executes and keeps the escape pending. */
    vt_control(t, c);
}

static void vt_esc_inter(tty_t *t, unsigned char c)
{
    if (c == 0x1b)
    {
        vt_begin_esc(t);
        return;
    }
    if (c == 0x18 || c == 0x1a)
    {
        t->parse_state = VT_GROUND;
        return;
    }
    if (c >= 0x20 && c <= 0x2f)
        return; /* more intermediates */
    if (c >= 0x30 && c <= 0x7e)
    {
        t->parse_state = VT_GROUND; /* final: consumed */
        return;
    }
    vt_control(t, c);
}

static void vt_csi(tty_t *t, unsigned char c)
{
    if (c == 0x1b)
    {
        vt_begin_esc(t);
        return;
    }
    if (c == 0x18 || c == 0x1a)
    {
        t->parse_state = VT_GROUND;
        return;
    }
    if (c < 0x20 || c == 0x7f)
    {
        vt_control(t, c);
        return;
    }
    if (c >= '0' && c <= '9')
    {
        vt_param_digit(t, c);
        return;
    }
    if (c == ';')
    {
        vt_param_next(t);
        return;
    }
    if (c == ':')
    {
        t->parse_overflow = 1; /* sub-parameters are not supported */
        return;
    }
    if (c >= 0x3c && c <= 0x3f)
    {
        if (t->parse_params_n == 1 && !t->parse_param_digits &&
            !t->parse_private)
            t->parse_private = c;
        else
            t->parse_overflow = 1;
        return;
    }
    if (c >= 0x20 && c <= 0x2f)
    {
        t->parse_inter = c;
        return;
    }

    /* 0x40..0x7e: final byte. */
    vt_param_flush(t);
    vt_csi_dispatch(t, c);
    t->parse_state = VT_GROUND;
}

static void vt_osc(tty_t *t, unsigned char c)
{
    if (c == 0x07 || c == 0x9c) /* BEL or 8-bit ST */
    {
        t->parse_state = VT_GROUND;
        return;
    }
    if (c == 0x1b)
    {
        t->parse_state = VT_OSC_ESC;
        return;
    }
    if (c == 0x18 || c == 0x1a)
    {
        t->parse_state = VT_GROUND;
        return;
    }
    /* Title or other payload: consumed, never printed. */
}

static void vt_osc_esc(tty_t *t, unsigned char c)
{
    if (c == '\\') /* ST */
    {
        t->parse_state = VT_GROUND;
        return;
    }
    if (c == 0x1b)
        return; /* ESC ESC: keep waiting for ST */
    /* An ESC that is not ST aborts the OSC and starts a new escape
     * sequence with this byte. */
    t->parse_state = VT_ESC;
    vt_esc(t, c);
}

/* Feed one byte of the (OPOST-processed) output stream to the parser. */
void tty_vt_feed(tty_t *t, unsigned char c)
{
    if (!t || !t->screen.cells)
        return;

    switch (t->parse_state)
    {
    case VT_ESC:
        vt_esc(t, c);
        break;
    case VT_ESC_INTER:
        vt_esc_inter(t, c);
        break;
    case VT_CSI:
        vt_csi(t, c);
        break;
    case VT_OSC:
        vt_osc(t, c);
        break;
    case VT_OSC_ESC:
        vt_osc_esc(t, c);
        break;
    case VT_GROUND:
    default:
        vt_ground(t, c);
        break;
    }
}

/* Parser and column state of a freshly initialized terminal. */
void tty_vt_reset(tty_t *t)
{
    if (!t)
        return;
    t->parse_state = VT_GROUND;
    t->parse_cur = 0;
    t->parse_params_n = 0;
    t->parse_param_digits = 0;
    t->parse_private = 0;
    t->parse_inter = 0;
    t->parse_overflow = 0;
    t->out_col = 0;
}

/* ------------------------------------------------------------------ */
/* OPOST                                                               */

/* Advance the output column for one byte.  The column runs 0..cols
 * (cols meaning "just wrote the last column, the next character wraps"),
 * which is all ONOCR needs. */
static unsigned opost_col(unsigned col, unsigned cols, unsigned char c)
{
    if (c == '\r')
        return 0;
    if (c == '\b')
        return col ? col - 1 : 0;
    if (c == '\t')
    {
        col = (col / 8 + 1) * 8;
        return col > cols ? cols : col;
    }
    if (c < 0x20 || c == 0x7f)
        return col;
    if (col >= cols)
        col = 0; /* the terminal wrapped before this character */
    return col + 1;
}

/* Apply output processing (OPOST) to one byte.  Returns the number of
 * bytes written to @out (0..2) and keeps the output column in sync. */
size_t tty_opost_byte(tty_t *t, unsigned char c, unsigned char out[2])
{
    const tcflag_t oflag = t->tio.c_oflag;
    const unsigned cols = t->ws.ws_col ? t->ws.ws_col : 1;
    unsigned       col = t->out_col;
    size_t         n = 0;

    if (!(oflag & OPOST))
    {
        out[n++] = c;
        t->out_col = opost_col(col, cols, c);
        return n;
    }

    if (c == '\r' && (oflag & OCRNL))
        c = '\n';

    if (c == '\r')
    {
        if ((oflag & ONOCR) && col == 0)
            return 0; /* CR at column 0 is not output */
        out[n++] = c;
        t->out_col = 0;
        return n;
    }
    if (c == '\n')
    {
        if (oflag & ONLCR)
        {
            out[n++] = '\r';
            col = 0;
        }
        out[n++] = c;
        t->out_col = (oflag & ONLRET) ? 0 : col;
        return n;
    }

    out[n++] = c;
    t->out_col = opost_col(col, cols, c);
    return n;
}
