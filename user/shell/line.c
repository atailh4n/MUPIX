// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/shell/line.c - line editor for the MUPIX shell (plan 00 H2).
 *
 * The H4 key table is handled here: Left/Right/Up/Down, Home/End, Delete,
 * Backspace, Ctrl-A/E/B/F/K/U/W/L/D/T/Y, Ctrl-C (cancel the line) and
 * Ctrl-Z (the caller forwards the stop to the foreground job).  Up/Down
 * browse the history module; this file never stores history itself (H8).
 *
 * Rendering is winsize aware: the prompt and the buffer are treated as one
 * continuous byte stream that wraps at ws_col, and the cursor is moved back
 * to its logical position with relative CSI moves.  A window size change
 * erases the old layout and redraws (H5), which is what SIGWINCH triggers in
 * sh_line_read().
 *
 * Input is a raw byte stream from fd 0 (consrv hands the console tty over
 * in raw mode, so the shell owns echo and editing).  The byte decoder here
 * recognizes only the H4 key sequences (CSI/SS3 arrows, Home/End, "~"
 * forms, Delete); everything else is an ordinary byte.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "exec.h"
#include "history.h"
#include "line.h"

#ifndef LINE_EDIT_HOST_TEST
#include <console.h>
#include <signal.h>
#endif

#define COMP_MAX 64
#define COMP_LEN 160

/* Keys produced by the byte decoder and consumed by line_exec(). */
enum line_key
{
    LK_NONE = 0,
    LK_CHAR,
    LK_LEFT,
    LK_RIGHT,
    LK_UP,
    LK_DOWN,
    LK_HOME,
    LK_END,
    LK_DELETE,
    LK_BACKSPACE,
    LK_ENTER,
    LK_TAB,
    LK_CTRL_A,
    LK_CTRL_B,
    LK_CTRL_C,
    LK_CTRL_D,
    LK_CTRL_E,
    LK_CTRL_F,
    LK_CTRL_K,
    LK_CTRL_L,
    LK_CTRL_T,
    LK_CTRL_U,
    LK_CTRL_W,
    LK_CTRL_Y,
    LK_CTRL_Z,
};

/* Incomplete escape sequence state. */
enum
{
    DEC_GROUND = 0,
    DEC_ESC,
    DEC_CSI,
    DEC_SS3,
};

/* ------------------------------------------------------------------ */
/* Output helpers                                                     */

static void line_out(sh_line_t *ln, const char *s, int n)
{
    if (ln && ln->out && s && n > 0)
        ln->out(ln->io_ctx, s, n);
}

static void line_str(sh_line_t *ln, const char *s)
{
    line_out(ln, s, (int)strlen(s));
}

/* "\x1b[<n><final>" for n >= 1. */
static void line_csi(sh_line_t *ln, int n, char final)
{
    char seq[16];
    int digits[10];
    int d = 0;
    int k = 0;

    if (n <= 0)
        return;
    while (n > 0 && d < (int)(sizeof digits / sizeof digits[0]))
    {
        digits[d++] = n % 10;
        n /= 10;
    }
    seq[k++] = '\x1b';
    seq[k++] = '[';
    while (d > 0)
        seq[k++] = (char)('0' + digits[--d]);
    seq[k++] = final;
    line_out(ln, seq, k);
}

/* ------------------------------------------------------------------ */
/* Rendering                                                          */

/*
 * Erase from the prompt's first cell and redraw prompt + buffer, then put
 * the cursor back at the logical position.
 *
 * Positions are "virtual columns": prompt_len + offset from the start of
 * the prompt.  A row is v / cols.  When a text ends exactly on a wrap
 * boundary the terminal keeps the cursor in the last column with a pending
 * wrap, so an explicit CR/LF makes the next row real before clearing.
 */
static void line_render(sh_line_t *ln)
{
    int cols = ln->cols ? (int)ln->cols : 80;
    int end_v;
    int end_row;
    int end_col;
    int target_v;
    int t_row;
    int t_col;

    if (!ln || !ln->out)
        return;

    line_out(ln, "\r", 1);
    line_csi(ln, ln->cur_row, 'A');

    line_out(ln, ln->prompt, ln->prompt_len);
    line_out(ln, ln->buf, ln->len);

    end_v = ln->prompt_len + ln->len;
    end_row = end_v / cols;
    end_col = end_v % cols;
    if (end_v > 0 && end_col == 0)
    {
        line_out(ln, "\r\n", 2);
        end_row++;
    }
    line_out(ln, "\x1b[J", 3);

    target_v = ln->prompt_len + ln->cursor;
    t_row = target_v / cols;
    t_col = target_v % cols;
    if (t_row < end_row)
        line_csi(ln, end_row - t_row, 'A');
    else if (t_row > end_row)
        line_csi(ln, t_row - end_row, 'B');
    line_out(ln, "\r", 1);
    line_csi(ln, t_col, 'C');

    ln->cur_row = t_row;
    ln->cur_col = t_col;
    ln->drawn = 1;
}

/* Resize-aware repaint: erase the old layout and redraw at the new width
 * (H5).  Before the first draw only the stored size changes. */
void sh_line_set_winsize(sh_line_t *ln, unsigned rows, unsigned cols)
{
    if (!ln)
        return;
    if (rows == 0)
        rows = 24;
    if (cols == 0)
        cols = 80;
    if (rows == ln->rows && cols == ln->cols)
        return;

    if (ln->drawn)
    {
        line_out(ln, "\r", 1);
        line_csi(ln, ln->cur_row, 'A');
        line_out(ln, "\x1b[J", 3);
        ln->cur_row = 0;
        ln->cur_col = 0;
    }
    ln->rows = rows;
    ln->cols = cols;
    if (ln->drawn)
        line_render(ln);
}

/* Repaint the current line and prompt without changing the window size. */
void sh_line_redraw(sh_line_t *ln)
{
    if (ln && ln->drawn)
        line_render(ln);
}

/* ------------------------------------------------------------------ */
/* Lifetime                                                           */

/* Start a fresh line: empty buffer, cursor at 0, history not browsing.
 * The kill ring is deliberately kept across lines. */
void sh_line_reset(sh_line_t *ln)
{
    if (!ln)
        return;
    ln->len = 0;
    ln->cursor = 0;
    if (ln->buf && ln->cap > 0)
        ln->buf[0] = '\0';
    ln->hist_pos = -1;
    ln->saved_len = 0;
    ln->dec_state = DEC_GROUND;
    ln->dec_len = 0;
    ln->cur_row = 0;
    ln->cur_col = 0;
    ln->drawn = 0;
    ln->last_kill = 0;
}

/* Prepare @ln to edit into @buf (cap bytes) under @prompt. */
int sh_line_init(sh_line_t *ln, char *buf, int cap, const char *prompt)
{
    if (!ln || !buf || cap <= 0)
        return -1;
    memset(ln, 0, sizeof *ln);
    ln->buf = buf;
    ln->cap = cap;
    ln->prompt = prompt ? prompt : "";
    ln->prompt_len = (int)strlen(ln->prompt);
    ln->rows = 24;
    ln->cols = 80;
    sh_line_reset(ln);
    return 0;
}

/* Install the byte source, the byte sink and their shared context. */
void sh_line_set_io(sh_line_t *ln, sh_line_input_fn in,
                    sh_line_output_fn out, void *ctx)
{
    if (!ln)
        return;
    ln->in = in;
    ln->out = out;
    ln->io_ctx = ctx;
}

/* Install the Ctrl-Z sink (forwarding the stop to the foreground job). */
void sh_line_set_stop(sh_line_t *ln, sh_line_stop_fn stop)
{
    if (ln)
        ln->stop = stop;
}

/* ------------------------------------------------------------------ */
/* Basic editing                                                      */

static void line_insert(sh_line_t *ln, int c)
{
    if (ln->len >= ln->cap - 1)
        return;
    for (int i = ln->len; i > ln->cursor; i--)
        ln->buf[i] = ln->buf[i - 1];
    ln->buf[ln->cursor] = (char)c;
    ln->len++;
    ln->cursor++;
    ln->buf[ln->len] = '\0';
}

/* Delete the byte at the cursor (Delete, Ctrl-D on a non-empty line). */
static void line_delete_at(sh_line_t *ln)
{
    if (ln->cursor >= ln->len)
        return;
    for (int i = ln->cursor; i < ln->len - 1; i++)
        ln->buf[i] = ln->buf[i + 1];
    ln->len--;
    ln->buf[ln->len] = '\0';
}

static void line_delete_before(sh_line_t *ln)
{
    if (ln->cursor <= 0)
        return;
    ln->cursor--;
    line_delete_at(ln);
}

/* Ctrl-T: swap the two characters around the cursor (the last two when the
 * cursor is at the end). */
static void line_transpose(sh_line_t *ln)
{
    char t;

    if (ln->len < 2 || ln->cursor == 0)
        return;
    if (ln->cursor == ln->len)
    {
        t = ln->buf[ln->len - 2];
        ln->buf[ln->len - 2] = ln->buf[ln->len - 1];
        ln->buf[ln->len - 1] = t;
    }
    else
    {
        t = ln->buf[ln->cursor - 1];
        ln->buf[ln->cursor - 1] = ln->buf[ln->cursor];
        ln->buf[ln->cursor] = t;
        ln->cursor++;
    }
}

/* ------------------------------------------------------------------ */
/* Kill ring                                                          */

static sh_line_kill_t *line_kill_last(sh_line_t *ln)
{
    if (!ln || ln->kill_count == 0)
        return NULL;
    return &ln->kill[(ln->kill_head + SH_LINE_KILL_SLOTS - 1) %
                     SH_LINE_KILL_SLOTS];
}

/*
 * Record @text on the ring.  A kill right after another kill extends the
 * newest entry: a backward kill prepends (its text lies left of the old),
 * a forward kill appends.  Overflow is dropped from the end farthest from
 * the cursor so a yank keeps the text nearest to it.
 */
static void line_kill_push(sh_line_t *ln, const char *text, int len,
                           int backward)
{
    sh_line_kill_t *slot;

    if (len <= 0)
    {
        ln->last_kill = 0;
        return;
    }

    slot = ln->last_kill ? line_kill_last(ln) : NULL;
    if (slot)
    {
        int room = SH_LINE_KILL_MAX - 1 - slot->len;

        if (backward)
        {
            int keep = len < room ? len : room;

            if (keep > 0)
            {
                /* Shift the old text right (the regions overlap). */
                for (int i = slot->len - 1; i >= 0; i--)
                    slot->text[i + keep] = slot->text[i];
                memcpy(slot->text, text + len - keep, (size_t)keep);
                slot->len += keep;
            }
        }
        else
        {
            int keep = len < room ? len : room;

            if (keep > 0)
            {
                memcpy(slot->text + slot->len, text, (size_t)keep);
                slot->len += keep;
            }
        }
    }
    else
    {
        int keep = len < SH_LINE_KILL_MAX - 1 ? len : SH_LINE_KILL_MAX - 1;
        int from = backward ? len - keep : 0;

        slot = &ln->kill[ln->kill_head];
        ln->kill_head = (ln->kill_head + 1) % SH_LINE_KILL_SLOTS;
        if (ln->kill_count < SH_LINE_KILL_SLOTS)
            ln->kill_count++;
        memcpy(slot->text, text + from, (size_t)keep);
        slot->len = keep;
    }
    slot->text[slot->len] = '\0';
    ln->last_kill = 1;
}

/* Ctrl-Y: insert the newest killed text at the cursor. */
static void line_kill_yank(sh_line_t *ln)
{
    sh_line_kill_t *slot = line_kill_last(ln);

    if (!slot)
        return;
    for (int i = 0; i < slot->len; i++)
        line_insert(ln, (unsigned char)slot->text[i]);
}

/* Ctrl-K: kill from the cursor to the end of the line. */
static void line_kill_forward(sh_line_t *ln)
{
    int n = ln->len - ln->cursor;

    if (n <= 0)
    {
        ln->last_kill = 0;
        return;
    }
    line_kill_push(ln, ln->buf + ln->cursor, n, 0);
    ln->len = ln->cursor;
    ln->buf[ln->len] = '\0';
}

/* Kill [start, cursor), shifting the tail left. */
static void line_kill_range(sh_line_t *ln, int start)
{
    int n = ln->cursor - start;

    if (n <= 0)
    {
        ln->last_kill = 0;
        return;
    }
    line_kill_push(ln, ln->buf + start, n, 1);
    for (int i = start; i + n < ln->len; i++)
        ln->buf[i] = ln->buf[i + n];
    ln->len -= n;
    ln->cursor = start;
    ln->buf[ln->len] = '\0';
}

/* Ctrl-U: kill the whole line (H4). */
static void line_kill_line(sh_line_t *ln)
{
    if (ln->len == 0)
    {
        ln->last_kill = 0;
        return;
    }
    line_kill_push(ln, ln->buf, ln->len, 1);
    ln->len = 0;
    ln->cursor = 0;
    ln->buf[0] = '\0';
}

/* Ctrl-W: kill the word before the cursor, including the whitespace that
 * separates it from the previous word (readline's unix-word-rubout). */
static void line_kill_word(sh_line_t *ln)
{
    int start = ln->cursor;

    while (start > 0)
    {
        if (ln->buf[start - 1] != ' ' && ln->buf[start - 1] != '\t')
            break;
        start--;
    }
    while (start > 0 && ln->buf[start - 1] != ' ' && ln->buf[start - 1] != '\t')
        start--;
    line_kill_range(ln, start);
}

/* ------------------------------------------------------------------ */
/* History browsing (the storage is history.c's)                      */

static void line_copy(sh_line_t *ln, const char *src, int n)
{
    if (n > ln->cap - 1)
        n = ln->cap - 1;
    for (int i = 0; i < n; i++)
        ln->buf[i] = src[i];
    ln->len = n;
    ln->cursor = n;
    ln->buf[n] = '\0';
}

static void line_history_up(sh_line_t *ln)
{
    const char *entry;

    if (history_count() == 0)
        return;
    if (ln->hist_pos < 0)
    {
        int n = ln->len;

        if (n > SH_LINE_SAVED_MAX - 1)
            n = SH_LINE_SAVED_MAX - 1;
        for (int i = 0; i < n; i++)
            ln->saved[i] = ln->buf[i];
        ln->saved[n] = '\0';
        ln->saved_len = n;
        ln->hist_pos = 0;
    }
    else if (ln->hist_pos + 1 < history_count())
    {
        ln->hist_pos++;
    }
    else
    {
        return;
    }

    entry = history_get(ln->hist_pos);
    if (entry)
        line_copy(ln, entry, (int)strlen(entry));
}

static void line_history_down(sh_line_t *ln)
{
    const char *entry;

    if (ln->hist_pos < 0)
        return;
    ln->hist_pos--;
    if (ln->hist_pos < 0)
    {
        line_copy(ln, ln->saved, ln->saved_len);
        return;
    }
    entry = history_get(ln->hist_pos);
    if (entry)
        line_copy(ln, entry, (int)strlen(entry));
}

/* ------------------------------------------------------------------ */
/* Ctrl-L                                                             */

static void line_clear_screen(sh_line_t *ln)
{
    line_str(ln, "\x1b[2J\x1b[H");
    ln->cur_row = 0;
    ln->cur_col = 0;
    line_render(ln);
}

/* ------------------------------------------------------------------ */
/* TAB completion                                                     */

/*
 * Completion needs the MUPIX directory API (readdir/stat on a raw fd), so
 * the host editor test compiles it out; it is not part of the H4 table.
 */
#ifndef LINE_EDIT_HOST_TEST

typedef struct
{
    char name[COMP_LEN];
    int is_dir;
} comp_entry;

static comp_entry g_comp[COMP_MAX];
static int g_ncomp;

static int c_strlen(const char *s)
{
    int n = 0;

    while (s && s[n])
        n++;
    return n;
}

static int c_strcmp(const char *a, const char *b)
{
    while (*a && *a == *b)
    {
        a++;
        b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

static int starts_with(const char *s, const char *prefix)
{
    while (*prefix)
    {
        if (*s != *prefix)
            return 0;
        s++;
        prefix++;
    }
    return 1;
}

static void comp_reset(void)
{
    g_ncomp = 0;
}

static void comp_add(const char *name, int is_dir)
{
    if (g_ncomp >= COMP_MAX || !name || !name[0])
        return;
    for (int i = 0; i < g_ncomp; i++)
        if (c_strcmp(g_comp[i].name, name) == 0)
            return;
    {
        int n = c_strlen(name);
        int k = 0;

        for (int i = 0; i < n && k < COMP_LEN - 1; i++)
            g_comp[g_ncomp].name[k++] = name[i];
        g_comp[g_ncomp].name[k] = '\0';
        g_comp[g_ncomp].is_dir = is_dir;
        g_ncomp++;
    }
}

/* Add every directory entry in dir that starts with prefix. */
static void scan_dir(const char *dir, const char *prefix, int with_dir_prefix)
{
    char name[256];
    char full[512];
    int fd = open(dir, O_RDONLY);

    if (fd < 0)
        return;

    while (readdir(fd, name, sizeof(name)) == 0)
    {
        struct mupix_stat st;
        int is_dir = 0;
        int k = 0;

        if (!starts_with(name, prefix))
            continue;

        if (with_dir_prefix)
        {
            for (int i = 0; dir[i] && k < (int)sizeof(full) - 1; i++)
                full[k++] = dir[i];
            if (k > 0 && full[k - 1] != '/' && k < (int)sizeof(full) - 1)
                full[k++] = '/';
        }
        for (int i = 0; name[i] && k < (int)sizeof(full) - 1; i++)
            full[k++] = name[i];
        full[k] = '\0';

        if (stat(full, &st) == 0 && st.type == MUPIX_S_IFDIR)
            is_dir = 1;
        comp_add(full, is_dir);
    }
    close(fd);
}

/* Complete a command word: builtins + executables in PATH. */
static void complete_command(const char *prefix)
{
    const char *path = sh_env_get("PATH");

    for (int i = 0; i < sh_builtin_count(); i++)
        if (starts_with(sh_builtin_name(i), prefix))
            comp_add(sh_builtin_name(i), 0);

    if (!path || !*path)
        path = "/";

    {
        const char *q = path;

        for (;;)
        {
            const char *p = q;
            char dir[256];
            int n = 0;

            while (*p && *p != ':')
                p++;
            for (const char *r = q; r < p && n < (int)sizeof(dir) - 1; r++)
                dir[n++] = *r;
            dir[n] = '\0';
            if (n == 0)
            {
                dir[0] = '.';
                dir[1] = '\0';
            }

            scan_dir(dir, prefix, 0);
            if (*p != ':')
                break;
            q = p + 1;
        }
    }
}

/* Complete a path word: the directory part of the prefix. */
static void complete_path(const char *word)
{
    char dir[512];
    const char *base;
    const char *slash = 0;

    for (const char *p = word; *p; p++)
        if (*p == '/')
            slash = p;

    if (slash)
    {
        int n = (int)(slash - word);

        if (n == 0)
        {
            dir[0] = '/';
            dir[1] = '\0';
        }
        else
        {
            for (int i = 0; i < n && i < (int)sizeof(dir) - 1; i++)
                dir[i] = word[i];
            dir[n] = '\0';
        }
        base = slash + 1;
    }
    else
    {
        dir[0] = '.';
        dir[1] = '\0';
        base = word;
    }

    scan_dir(dir, base, slash != 0);
}

static void replace_word(sh_line_t *ln, int start, const comp_entry *c)
{
    const int old = ln->len - start;
    const int n = c_strlen(c->name);
    int k = ln->len;

    for (int i = old; i < n && k < ln->cap - 2; i++)
        ln->buf[k++] = c->name[i];
    ln->buf[k++] = c->is_dir ? '/' : ' ';
    ln->len = k;
    ln->cursor = k;
    ln->buf[k] = '\0';
}

/* Complete the word before the cursor; only at the end of the line. */
static void line_complete(sh_line_t *ln)
{
    int start = ln->len;

    while (start > 0 && ln->buf[start - 1] != ' ' &&
           ln->buf[start - 1] != '\t')
        start--;

    comp_reset();
    if (start == 0)
    {
        int has_slash = 0;

        for (int i = 0; i < ln->len; i++)
            if (ln->buf[i] == '/')
                has_slash = 1;
        if (has_slash)
            complete_path(&ln->buf[start]);
        else
            complete_command(&ln->buf[start]);
    }
    else
    {
        complete_path(&ln->buf[start]);
    }

    if (g_ncomp == 1)
    {
        replace_word(ln, start, &g_comp[0]);
    }
    else if (g_ncomp > 1)
    {
        line_str(ln, "\n");
        for (int i = 0; i < g_ncomp; i++)
        {
            line_str(ln, g_comp[i].name);
            if (g_comp[i].is_dir)
                line_str(ln, "/");
            line_str(ln, "\n");
        }
        /*
         * The listing may have scrolled the screen, so forget the old
         * layout: line_render() rewrites the prompt and the line where the
         * cursor is now.
         */
        ln->cur_row = 0;
        ln->cur_col = 0;
    }
}

#else /* LINE_EDIT_HOST_TEST */

static void line_complete(sh_line_t *ln)
{
    (void)ln;
}

#endif /* LINE_EDIT_HOST_TEST */

/* ------------------------------------------------------------------ */
/* Key decoding                                                       */

static int line_csi_key(sh_line_t *ln, int final)
{
    int p = 0;

    for (int i = 0; i < ln->dec_len; i++)
    {
        if (ln->dec_seq[i] >= '0' && ln->dec_seq[i] <= '9')
            p = p * 10 + (ln->dec_seq[i] - '0');
        else
            break; /* modifiers (";5") are ignored */
    }

    switch (final)
    {
    case 'A':
        return LK_UP;
    case 'B':
        return LK_DOWN;
    case 'C':
        return LK_RIGHT;
    case 'D':
        return LK_LEFT;
    case 'H':
        return LK_HOME;
    case 'F':
        return LK_END;
    case '~':
        switch (p)
        {
        case 1:
        case 7:
            return LK_HOME;
        case 3:
            return LK_DELETE;
        case 4:
        case 8:
            return LK_END;
        default:
            return LK_NONE;
        }
    default:
        return LK_NONE;
    }
}

static int line_ss3_key(int final)
{
    switch (final)
    {
    case 'A':
        return LK_UP;
    case 'B':
        return LK_DOWN;
    case 'C':
        return LK_RIGHT;
    case 'D':
        return LK_LEFT;
    case 'H':
        return LK_HOME;
    case 'F':
        return LK_END;
    default:
        return LK_NONE;
    }
}

/*
 * Consume one byte.  Returns a key (LK_*) or LK_NONE while a sequence is
 * still incomplete or the byte has no editing meaning.
 */
static int line_decode(sh_line_t *ln, int byte, int *ch)
{
    *ch = 0;

    switch (ln->dec_state)
    {
    case DEC_ESC:
        if (byte == '[')
        {
            ln->dec_state = DEC_CSI;
            ln->dec_len = 0;
            return LK_NONE;
        }
        if (byte == 'O')
        {
            ln->dec_state = DEC_SS3;
            ln->dec_len = 0;
            return LK_NONE;
        }
        ln->dec_state = DEC_GROUND;
        return line_decode(ln, byte, ch);

    case DEC_CSI:
        if (byte >= 0x20 && byte <= 0x3f)
        {
            if (ln->dec_len < (int)sizeof ln->dec_seq)
                ln->dec_seq[ln->dec_len++] = (unsigned char)byte;
            return LK_NONE;
        }
        ln->dec_state = DEC_GROUND;
        if (byte < 0x20) /* aborted sequence: the byte is not swallowed */
            return line_decode(ln, byte, ch);
        return line_csi_key(ln, byte);

    case DEC_SS3:
        ln->dec_state = DEC_GROUND;
        return line_ss3_key(byte);

    default:
        break;
    }

    if (byte == 0x1b)
    {
        ln->dec_state = DEC_ESC;
        return LK_NONE;
    }

    switch (byte)
    {
    case '\r':
    case '\n':
        return LK_ENTER;
    case '\t':
        return LK_TAB;
    case 0x08:
    case 0x7f:
        return LK_BACKSPACE;
    case 0x01:
        return LK_CTRL_A;
    case 0x02:
        return LK_CTRL_B;
    case 0x03:
        return LK_CTRL_C;
    case 0x04:
        return LK_CTRL_D;
    case 0x05:
        return LK_CTRL_E;
    case 0x06:
        return LK_CTRL_F;
    case 0x0b:
        return LK_CTRL_K;
    case 0x0c:
        return LK_CTRL_L;
    case 0x14:
        return LK_CTRL_T;
    case 0x15:
        return LK_CTRL_U;
    case 0x17:
        return LK_CTRL_W;
    case 0x19:
        return LK_CTRL_Y;
    case 0x1a:
        return LK_CTRL_Z;
    default:
        break;
    }

    /* Printable bytes, including the individual bytes of UTF-8: the
     * editor is byte-based (no wide-character editing). */
    if (byte >= 0x20 && byte != 0x7f)
    {
        *ch = byte;
        return LK_CHAR;
    }
    return LK_NONE;
}

/* ------------------------------------------------------------------ */
/* The H4 key table                                                   */

static int line_exec(sh_line_t *ln, int key, int ch)
{
    int status = SH_LINE_MORE;
    int redraw = 1;
    int is_kill = 0;

    switch (key)
    {
    case LK_CHAR:
        line_insert(ln, ch);
        break;
    case LK_LEFT:
        if (ln->cursor > 0)
            ln->cursor--;
        break;
    case LK_RIGHT:
        if (ln->cursor < ln->len)
            ln->cursor++;
        break;
    case LK_UP:
        line_history_up(ln);
        break;
    case LK_DOWN:
        line_history_down(ln);
        break;
    case LK_HOME:
        ln->cursor = 0;
        break;
    case LK_END:
        ln->cursor = ln->len;
        break;
    case LK_DELETE:
        line_delete_at(ln);
        break;
    case LK_BACKSPACE:
        line_delete_before(ln);
        break;
    case LK_ENTER:
        status = SH_LINE_ACCEPT;
        redraw = 0;
        break;
    case LK_TAB:
        if (ln->cursor == ln->len)
            line_complete(ln);
        break;
    case LK_CTRL_A:
        ln->cursor = 0;
        break;
    case LK_CTRL_B:
        if (ln->cursor > 0)
            ln->cursor--;
        break;
    case LK_CTRL_C:
        status = SH_LINE_CANCELLED;
        redraw = 0;
        break;
    case LK_CTRL_D:
        if (ln->len == 0)
        {
            status = SH_LINE_EOF;
            redraw = 0;
        }
        else
        {
            line_delete_at(ln);
        }
        break;
    case LK_CTRL_E:
        ln->cursor = ln->len;
        break;
    case LK_CTRL_F:
        if (ln->cursor < ln->len)
            ln->cursor++;
        break;
    case LK_CTRL_K:
        line_kill_forward(ln);
        is_kill = 1;
        break;
    case LK_CTRL_L:
        line_clear_screen(ln);
        redraw = 0;
        break;
    case LK_CTRL_T:
        line_transpose(ln);
        break;
    case LK_CTRL_U:
        line_kill_line(ln);
        is_kill = 1;
        break;
    case LK_CTRL_W:
        line_kill_word(ln);
        is_kill = 1;
        break;
    case LK_CTRL_Y:
        line_kill_yank(ln);
        break;
    case LK_CTRL_Z:
        status = SH_LINE_STOP;
        redraw = 0;
        break;
    default:
        redraw = 0;
        break;
    }

    /* A kill right after another kill extends the ring entry; any other
     * command ends the sequence. */
    if (!is_kill)
        ln->last_kill = 0;
    if (redraw)
        line_render(ln);
    return status;
}

/* Feed one input byte through the decoder and the H4 key table. */
int sh_line_feed(sh_line_t *ln, int byte)
{
    int ch = 0;
    int key;

    if (!ln)
        return SH_LINE_INTERRUPTED;
    if (byte == SH_LINE_IN_EOF)
        return SH_LINE_EOF;
    if (byte == SH_LINE_IN_INTR)
        return SH_LINE_INTERRUPTED;

    key = line_decode(ln, byte & 0xff, &ch);
    if (key == LK_NONE)
        return SH_LINE_MORE;
    return line_exec(ln, key, ch);
}

/* Read through the input callback until the line is accepted, cancelled
 * or the input ends. */
int sh_line_run(sh_line_t *ln)
{
    if (!ln || !ln->in || !ln->out)
        return SH_LINE_RUN_EOF;

    for (;;)
    {
        int st = sh_line_feed(ln, ln->in(ln->io_ctx));

        switch (st)
        {
        case SH_LINE_MORE:
            break;
        case SH_LINE_ACCEPT:
            line_out(ln, "\n", 1);
            return ln->len;
        case SH_LINE_CANCELLED:
            line_str(ln, "^C\n");
            sh_line_reset(ln);
            return 0;
        case SH_LINE_EOF:
            return SH_LINE_RUN_EOF;
        case SH_LINE_STOP:
            if (ln->stop)
                ln->stop(ln->io_ctx);
            line_render(ln);
            break;
        case SH_LINE_INTERRUPTED:
        default:
            return SH_LINE_RUN_INTR;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Interactive wrapper                                                */

#ifndef LINE_EDIT_HOST_TEST

/* Set from the SIGWINCH handler; int access is atomic on every supported
 * architecture and the libc has no sig_atomic_t yet. */
static volatile int g_line_winch;

static void line_winch_handler(int sig)
{
    (void)sig;
    g_line_winch = 1;
}

/* Ctrl-Z at the prompt: stop the foreground job, never the shell (H4). */
static void line_forward_stop(void *ctx)
{
    int fg;

    (void)ctx;
    fg = tcgetpgrp(0);
    if (fg > 0 && fg != getpgrp())
        kill(-fg, SIGTSTP);
}

static void line_query_winsize(sh_line_t *ln)
{
    struct winsize ws;

    if (ioctl(0, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0 && ws.ws_col > 0)
        sh_line_set_winsize(ln, ws.ws_row, ws.ws_col);
    else
        sh_line_set_winsize(ln, 24, 80);
}

#endif /* LINE_EDIT_HOST_TEST */

/* The console fds the interactive wrapper talks to: input on 0, output on
 * 1 (both callbacks share one context). */
typedef struct
{
    int in;
    int out;
} line_fds_t;

static int line_fd_input(void *ctx)
{
    line_fds_t *fds = ctx;
    char c;
    int r;

    r = (int)read(fds->in, &c, 1);
    if (r == 1)
        return (unsigned char)c;
    if (r == 0)
        return SH_LINE_IN_EOF;
    if (errno == EINTR)
        return SH_LINE_IN_INTR;
    return SH_LINE_IN_EOF;
}

static void line_fd_output(void *ctx, const char *s, int n)
{
    line_fds_t *fds = ctx;

    while (n > 0)
    {
        int w = (int)write(fds->out, s, n);

        if (w <= 0)
            break;
        s += w;
        n -= w;
    }
}

/* Interactive shell entry: fd 0/1, winsize query and SIGWINCH recovery. */
int sh_line_read(char *buf, int cap, const char *prompt, const char *path,
                 volatile int *cancel)
{
    sh_line_t ln;
    line_fds_t fds;

    (void)path; /* PATH is read from the executor environment. */
    if (sh_line_init(&ln, buf, cap, prompt) < 0)
        return -1;
    fds.in = 0;
    fds.out = 1;
    sh_line_set_io(&ln, line_fd_input, line_fd_output, &fds);

#ifdef LINE_EDIT_HOST_TEST
    return sh_line_run(&ln);
#else
    {
        struct sigaction sa;
        struct sigaction old;
        int have_winch = 0;

        sh_line_set_stop(&ln, line_forward_stop);

        memset(&sa, 0, sizeof sa);
        sa.sa_handler = line_winch_handler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
        g_line_winch = 0;
        if (sigaction(SIGWINCH, &sa, &old) == 0)
            have_winch = 1;
        line_query_winsize(&ln);

        for (;;)
        {
            int rc;

            if (g_line_winch)
            {
                g_line_winch = 0;
                line_query_winsize(&ln);
                /* H5: repaint after SIGWINCH even when the size is the
                 * same (set_winsize only redraws on a real change). */
                sh_line_redraw(&ln);
            }
            rc = sh_line_run(&ln);
            if (rc != SH_LINE_RUN_INTR)
            {
                if (have_winch)
                    sigaction(SIGWINCH, &old, 0);
                return rc;
            }
            /* SIGINT/SIGCONT asked to abandon the line; a plain
             * SIGWINCH interruption only needs a repaint and retry. */
            if (cancel && *cancel)
            {
                if (have_winch)
                    sigaction(SIGWINCH, &old, 0);
                return SH_LINE_RUN_INTR;
            }
        }
    }
#endif
}
