// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * tests/test_line_edit.c - host test for the real user/shell/line.c
 * (plan 00 H2/H4/H5).
 *
 * Scripted key sequences are fed through sh_line_feed() and the captured
 * output is replayed into a tiny screen model (CR/LF, backspace, printable
 * bytes and the CSI moves the editor uses: A/B/C, J, H, 2J), so every case
 * checks the line, the cursor and what the user would see.
 *
 * Covered: the whole H4 table (Left/Right/Up/Down, Home/End in their CSI,
 * SS3 and "~" forms, Delete, Backspace, Ctrl-A/E/B/F/K/U/W/L/D/T/Y),
 * Ctrl-C cancellation, Ctrl-Z stop forwarding, the kill ring and its
 * consecutive-kill merging, history browsing over the H1 module, the
 * window-size-aware redraw and the buffer bound.
 *
 * The editor core is driven directly; sh_line_read()'s terminal wiring
 * (TIOCGWINSZ, SIGWINCH) is the guest half and belongs to the shell
 * integration (H3/T5), there is no pty in the tree yet.
 */
#include <stdio.h>
#include <string.h>

#include "history.h"
#include "line.h"

/*
 * Each case starts from a fresh sh_line_t, feeds bytes with fx_feed(), and
 * replays the captured output into the screen model before checking the
 * line, the cursor and the visible rows.
 */

static int failures;

#define CHECK(cond, what)                                                     \
    do                                                                        \
    {                                                                         \
        if (!(cond))                                                          \
        {                                                                     \
            printf("FAIL line %d: %s\n", __LINE__, what);                      \
            failures++;                                                       \
        }                                                                     \
    } while (0)

/* ------------------------------------------------------------------ */
/* Screen model                                                       */

#define SCR_ROWS 24
#define SCR_COLS 80

typedef struct
{
    char cell[SCR_ROWS][SCR_COLS];
    int rows;
    int cols;
    int row;
    int col;
} screen_t;

static void screen_init(screen_t *s, int rows, int cols)
{
    memset(s, 0, sizeof *s);
    if (rows > SCR_ROWS)
        rows = SCR_ROWS;
    if (cols > SCR_COLS)
        cols = SCR_COLS;
    s->rows = rows;
    s->cols = cols;
    for (int r = 0; r < SCR_ROWS; r++)
        for (int c = 0; c < SCR_COLS; c++)
            s->cell[r][c] = ' ';
}

/* The terminal got narrower/wider; keep the cursor and the cells. */
static void screen_resize(screen_t *s, int rows, int cols)
{
    if (rows > SCR_ROWS)
        rows = SCR_ROWS;
    if (cols > SCR_COLS)
        cols = SCR_COLS;
    s->rows = rows;
    s->cols = cols;
    if (s->row >= rows)
        s->row = rows - 1;
    if (s->col >= cols)
        s->col = cols - 1;
}

static void screen_scroll(screen_t *s)
{
    for (int r = 1; r < s->rows; r++)
        memcpy(s->cell[r - 1], s->cell[r], (size_t)s->cols);
    for (int c = 0; c < s->cols; c++)
        s->cell[s->rows - 1][c] = ' ';
}

static void screen_put(screen_t *s, unsigned char c)
{
    if (s->col >= s->cols)
    {
        s->col = 0;
        s->row++;
    }
    if (s->row >= s->rows)
    {
        screen_scroll(s);
        s->row = s->rows - 1;
    }
    s->cell[s->row][s->col] = (char)c;
    s->col++;
}

static void screen_clear(screen_t *s)
{
    for (int r = 0; r < SCR_ROWS; r++)
        for (int c = 0; c < SCR_COLS; c++)
            s->cell[r][c] = ' ';
}

/* ED(0): erase from the cursor to the end of the display. */
static void screen_erase_to_end(screen_t *s)
{
    for (int c = s->col; c < s->cols; c++)
        s->cell[s->row][c] = ' ';
    for (int r = s->row + 1; r < s->rows; r++)
        for (int c = 0; c < s->cols; c++)
            s->cell[r][c] = ' ';
}

/* EL(0): erase from the cursor to the end of the line. */
static void screen_erase_line(screen_t *s)
{
    for (int c = s->col; c < s->cols; c++)
        s->cell[s->row][c] = ' ';
}

static void screen_feed(screen_t *s, const char *p, int n)
{
    int i = 0;

    while (i < n)
    {
        unsigned char c = (unsigned char)p[i];

        if (c == '\r')
        {
            s->col = 0;
            i++;
        }
        else if (c == '\n')
        {
            /* consrv runs OPOST|ONLCR, so a newline is a CR/LF. */
            s->col = 0;
            s->row++;
            if (s->row >= s->rows)
            {
                screen_scroll(s);
                s->row = s->rows - 1;
            }
            i++;
        }
        else if (c == '\b')
        {
            if (s->col > 0)
                s->col--;
            i++;
        }
        else if (c == '\t')
        {
            do
                screen_put(s, ' ');
            while (s->col % 8 != 0);
            i++;
        }
        else if (c == 0x1b && i + 1 < n && p[i + 1] == '[')
        {
            int j = i + 2;
            int num = 0;
            int have = 0;

            while (j < n && p[j] >= '0' && p[j] <= '9')
            {
                num = num * 10 + (p[j] - '0');
                have = 1;
                j++;
            }
            if (j >= n)
                break;
            if (!have)
                num = 1;
            switch (p[j])
            {
            case 'A':
                s->row -= num;
                break;
            case 'B':
                s->row += num;
                break;
            case 'C':
                s->col += num;
                break;
            case 'D':
                s->col -= num;
                break;
            case 'H':
                s->row = 0;
                s->col = 0;
                break;
            case 'J':
                if (num == 2)
                    screen_clear(s); /* ED(2) leaves the cursor alone */
                else
                    screen_erase_to_end(s);
                break;
            case 'K':
                screen_erase_line(s);
                break;
            default:
                break;
            }
            if (s->row < 0)
                s->row = 0;
            if (s->col < 0)
                s->col = 0;
            i = j + 1;
        }
        else
        {
            screen_put(s, c);
            i++;
        }
    }
}

/* One screen row as text, trailing blanks trimmed. */
static void screen_row(const screen_t *s, int row, char *out, int cap)
{
    int n = 0;

    if (row < 0 || row >= s->rows)
    {
        out[0] = '\0';
        return;
    }
    for (int c = 0; c < s->cols && n < cap - 1; c++)
        out[n++] = s->cell[row][c];
    while (n > 0 && out[n - 1] == ' ')
        n--;
    out[n] = '\0';
}

/* ------------------------------------------------------------------ */
/* Fixture: real sh_line_t + scripted input + captured output          */

typedef struct
{
    sh_line_t ln;
    char buf[128];
    char out[8192];
    int out_len;
    int out_fed;
    unsigned char in[512];
    int in_len;
    int in_pos;
    int stop_count;
    screen_t screen;
} fixture_t;

static int fx_input(void *ctx)
{
    fixture_t *f = ctx;

    if (f->in_pos >= f->in_len)
        return SH_LINE_IN_EOF;
    return f->in[f->in_pos++];
}

static void fx_output(void *ctx, const char *s, int n)
{
    fixture_t *f = ctx;

    for (int i = 0; i < n && f->out_len < (int)sizeof f->out - 1; i++)
        f->out[f->out_len++] = s[i];
    f->out[f->out_len] = '\0';
}

static void fx_stop(void *ctx)
{
    fixture_t *f = ctx;

    f->stop_count++;
}

static void fx_sync(fixture_t *f)
{
    screen_feed(&f->screen, f->out + f->out_fed, f->out_len - f->out_fed);
    f->out_fed = f->out_len;
}

static void fx_init(fixture_t *f, const char *prompt)
{
    memset(f, 0, sizeof *f);
    screen_init(&f->screen, 24, 80);
    sh_line_init(&f->ln, f->buf, (int)sizeof f->buf, prompt);
    sh_line_set_io(&f->ln, fx_input, fx_output, f);
    sh_line_set_stop(&f->ln, fx_stop);
}

static int fx_feed(fixture_t *f, int byte)
{
    int st = sh_line_feed(&f->ln, byte);

    fx_sync(f);
    return st;
}

static int fx_feed_str(fixture_t *f, const char *s)
{
    int st = SH_LINE_MORE;

    for (int i = 0; s[i]; i++)
        st = fx_feed(f, (unsigned char)s[i]);
    return st;
}

static void fx_script(fixture_t *f, const char *s)
{
    f->in_len = 0;
    f->in_pos = 0;
    for (int i = 0; s[i] && f->in_len < (int)sizeof f->in; i++)
        f->in[f->in_len++] = (unsigned char)s[i];
}

static void fx_resize(fixture_t *f, int rows, int cols)
{
    screen_resize(&f->screen, rows, cols);
    sh_line_set_winsize(&f->ln, (unsigned)rows, (unsigned)cols);
    fx_sync(f);
}

static void check_row(fixture_t *f, int row, const char *want, const char *what)
{
    char got[SCR_COLS + 1];

    screen_row(&f->screen, row, got, (int)sizeof got);
    if (strcmp(got, want) != 0)
    {
        printf("FAIL %s: row %d is \"%s\", want \"%s\"\n", what, row, got,
               want);
        failures++;
    }
}

static void check_cursor(fixture_t *f, int row, int col, const char *what)
{
    if (f->ln.cur_row != row || f->ln.cur_col != col)
    {
        printf("FAIL %s: cursor (%d,%d), want (%d,%d)\n", what, f->ln.cur_row,
               f->ln.cur_col, row, col);
        failures++;
    }
}

static void check_text(fixture_t *f, const char *want, const char *what)
{
    if (strcmp(f->buf, want) != 0)
    {
        printf("FAIL %s: line \"%s\", want \"%s\"\n", what, f->buf, want);
        failures++;
    }
}

/* ------------------------------------------------------------------ */
/* Key sequences                                                      */

#define K_LEFT "\x1b[D"
#define K_RIGHT "\x1b[C"
#define K_UP "\x1b[A"
#define K_DOWN "\x1b[B"
#define K_HOME "\x1b[H"
#define K_END "\x1b[F"
#define K_HOME_SS3 "\x1bOH"
#define K_END_SS3 "\x1bOF"
#define K_HOME_TILDE "\x1b[1~"
#define K_END_TILDE "\x1b[4~"
#define K_DELETE "\x1b[3~"

#define CTRL(c) ((c) & 0x1f)

/* ------------------------------------------------------------------ */
/* Tests                                                              */

static void test_basic_editing(void)
{
    fixture_t f;

    fx_init(&f, "> ");
    fx_feed_str(&f, "abc");
    CHECK(f.ln.len == 3, "typing extends the line");
    CHECK(f.ln.cursor == 3, "cursor follows typing");

    fx_feed_str(&f, K_LEFT);
    CHECK(f.ln.cursor == 2, "Left moves the cursor");
    fx_feed_str(&f, "X");
    check_text(&f, "abXc", "insert at the cursor");
    CHECK(f.ln.cursor == 3, "cursor after the inserted byte");

    fx_feed_str(&f, K_HOME);
    CHECK(f.ln.cursor == 0, "Home moves to the start");
    fx_feed_str(&f, K_RIGHT);
    CHECK(f.ln.cursor == 1, "Right moves the cursor");
    fx_feed_str(&f, K_END);
    CHECK(f.ln.cursor == 4, "End moves to the end");
    check_row(&f, 0, "> abXc", "basic editing is on screen");
}

static void test_home_end_variants(void)
{
    fixture_t f;

    fx_init(&f, "> ");
    fx_feed_str(&f, "abc");
    fx_feed_str(&f, K_HOME_SS3);
    CHECK(f.ln.cursor == 0, "SS3 Home");
    fx_feed_str(&f, K_END_SS3);
    CHECK(f.ln.cursor == 3, "SS3 End");
    fx_feed_str(&f, K_HOME_TILDE);
    CHECK(f.ln.cursor == 0, "CSI 1~ Home");
    fx_feed_str(&f, K_END_TILDE);
    CHECK(f.ln.cursor == 3, "CSI 4~ End");
    fx_feed_str(&f, "\x1b[7~");
    CHECK(f.ln.cursor == 0, "CSI 7~ Home");
    fx_feed_str(&f, "\x1b[8~");
    CHECK(f.ln.cursor == 3, "CSI 8~ End");
}

static void test_delete_backspace(void)
{
    fixture_t f;

    fx_init(&f, "> ");
    fx_feed_str(&f, "abc");
    fx_feed_str(&f, K_LEFT K_LEFT);
    CHECK(f.ln.cursor == 1, "cursor in the middle");

    fx_feed(&f, 0x7f); /* backspace: remove 'a' */
    check_text(&f, "bc", "backspace removes before the cursor");
    CHECK(f.ln.cursor == 0, "backspace moves the cursor left");

    fx_feed_str(&f, "xy");
    check_text(&f, "xybc", "typing after backspace");
    fx_feed(&f, 0x08); /* Ctrl-H is backspace too */
    check_text(&f, "xbc", "0x08 is backspace");

    fx_feed_str(&f, K_LEFT);
    fx_feed_str(&f, K_DELETE);
    check_text(&f, "bc", "Delete removes the byte at the cursor");

    fx_feed_str(&f, K_END);
    fx_feed_str(&f, K_DELETE);
    check_text(&f, "bc", "Delete at the end of the text is a no-op");
}

static void test_delete_key(void)
{
    fixture_t f;

    fx_init(&f, "> ");
    fx_feed_str(&f, "abc");
    fx_feed_str(&f, K_LEFT K_LEFT);
    fx_feed_str(&f, K_DELETE);
    check_text(&f, "ac", "Delete removes at the cursor");
    CHECK(f.ln.cursor == 1, "Delete keeps the cursor");

    fx_feed_str(&f, K_HOME);
    fx_feed_str(&f, K_DELETE);
    check_text(&f, "c", "Delete removes the first byte");
}

static void test_ctrl_motion(void)
{
    fixture_t f;

    fx_init(&f, "> ");
    fx_feed_str(&f, "hello");
    fx_feed(&f, CTRL('A'));
    CHECK(f.ln.cursor == 0, "Ctrl-A");
    fx_feed(&f, CTRL('F'));
    CHECK(f.ln.cursor == 1, "Ctrl-F");
    fx_feed(&f, CTRL('B'));
    CHECK(f.ln.cursor == 0, "Ctrl-B");
    fx_feed(&f, CTRL('E'));
    CHECK(f.ln.cursor == 5, "Ctrl-E");
}

static void test_kill_yank(void)
{
    fixture_t f;

    fx_init(&f, "> ");
    fx_feed_str(&f, "hello world");
    fx_feed_str(&f, K_LEFT K_LEFT K_LEFT K_LEFT K_LEFT);
    CHECK(f.ln.cursor == 6, "cursor before the last word");

    fx_feed(&f, CTRL('K'));
    check_text(&f, "hello ", "Ctrl-K kills to the end");
    fx_feed(&f, CTRL('Y'));
    check_text(&f, "hello world", "Ctrl-Y yanks the killed text");

    fx_feed(&f, CTRL('A'));
    fx_feed(&f, CTRL('K'));
    check_text(&f, "", "Ctrl-K at the start kills the line");
    fx_feed(&f, CTRL('Y'));
    check_text(&f, "hello world", "Ctrl-Y restores the whole line");

    fx_feed(&f, CTRL('U'));
    check_text(&f, "", "Ctrl-U kills the line");
    fx_feed(&f, CTRL('Y'));
    check_text(&f, "hello world", "Ctrl-Y after Ctrl-U");
}

static void test_kill_word_merge(void)
{
    fixture_t f;

    fx_init(&f, "> ");
    fx_feed_str(&f, "one two three");
    fx_feed(&f, CTRL('W'));
    check_text(&f, "one two ", "Ctrl-W kills the last word");
    fx_feed(&f, CTRL('W'));
    check_text(&f, "one ", "Ctrl-W again");
    fx_feed(&f, CTRL('Y'));
    check_text(&f, "one two three", "consecutive kills merge in the ring");
}

static void test_kill_ring_slots(void)
{
    fixture_t f;

    fx_init(&f, "> ");
    fx_feed_str(&f, "abc def");
    fx_feed(&f, CTRL('W'));
    check_text(&f, "abc ", "first kill");
    fx_feed_str(&f, "XY");
    fx_feed(&f, CTRL('W'));
    check_text(&f, "abc ", "second kill after typing");
    fx_feed(&f, CTRL('Y'));
    check_text(&f, "abc XY", "the newest kill is yanked, not the older one");
}

static void test_transpose(void)
{
    fixture_t f;

    fx_init(&f, "> ");
    fx_feed_str(&f, "ab");
    fx_feed(&f, CTRL('T'));
    check_text(&f, "ba", "Ctrl-T swaps the last two bytes");

    fx_init(&f, "> ");
    fx_feed_str(&f, "abcd");
    fx_feed_str(&f, K_LEFT);
    fx_feed(&f, CTRL('T'));
    check_text(&f, "abdc", "Ctrl-T swaps around the cursor");
    CHECK(f.ln.cursor == 4, "Ctrl-T advances the cursor");
}

static void test_ctrl_d(void)
{
    fixture_t f;
    int st;

    fx_init(&f, "> ");
    st = fx_feed(&f, CTRL('D'));
    CHECK(st == SH_LINE_EOF, "Ctrl-D on an empty line is EOF");

    fx_init(&f, "> ");
    fx_feed_str(&f, "abc");
    fx_feed(&f, CTRL('A'));
    fx_feed(&f, CTRL('D'));
    check_text(&f, "bc", "Ctrl-D deletes at the cursor");
    CHECK(f.ln.cursor == 0, "Ctrl-D keeps the cursor");
}

static void test_ctrl_l(void)
{
    fixture_t f;

    fx_init(&f, "> ");
    fx_feed_str(&f, "abc");
    fx_feed(&f, CTRL('L'));
    check_text(&f, "abc", "Ctrl-L keeps the line");
    CHECK(strstr(f.out, "\x1b[2J\x1b[H") != NULL, "Ctrl-L clears the screen");
    check_row(&f, 0, "> abc", "the line is redrawn at the top");
}

static void test_ctrl_c(void)
{
    fixture_t f;
    int st;

    fx_init(&f, "> ");
    fx_feed_str(&f, "abc");
    st = fx_feed(&f, CTRL('C'));
    CHECK(st == SH_LINE_CANCELLED, "Ctrl-C cancels");
}

static void test_history(void)
{
    fixture_t f;

    history_clear();
    history_add("first");
    history_add("second");

    fx_init(&f, "> ");
    fx_feed_str(&f, "draft");
    fx_feed_str(&f, K_UP);
    check_text(&f, "second", "Up shows the newest entry");
    fx_feed_str(&f, K_UP);
    check_text(&f, "first", "Up again shows the older entry");
    fx_feed_str(&f, K_UP);
    check_text(&f, "first", "Up at the oldest entry stays");
    fx_feed_str(&f, K_DOWN);
    check_text(&f, "second", "Down returns to the newer entry");
    fx_feed_str(&f, K_DOWN);
    check_text(&f, "draft", "Down restores the line being edited");
    fx_feed_str(&f, K_DOWN);
    check_text(&f, "draft", "Down past the newest entry stays");

    history_clear();
}

static void test_winsize(void)
{
    fixture_t f;

    fx_init(&f, "> ");
    fx_resize(&f, 24, 10);
    fx_feed_str(&f, "abcdefghij");
    check_cursor(&f, 1, 2, "cursor wraps at the terminal width");
    check_row(&f, 0, "> abcdefgh", "first wrapped row");
    check_row(&f, 1, "ij", "second wrapped row");

    fx_feed_str(&f, K_LEFT K_LEFT K_LEFT);
    CHECK(f.ln.cursor == 7, "cursor moved back");
    check_cursor(&f, 0, 9, "cursor on the first row");

    fx_resize(&f, 24, 20);
    check_cursor(&f, 0, 9, "resize keeps the logical cursor");
    check_row(&f, 0, "> abcdefghij", "resize redraws the line");

    fx_feed_str(&f, K_END);
    check_cursor(&f, 0, 12, "End after the resize");
}

static void test_buffer_bound(void)
{
    fixture_t f;

    fx_init(&f, "> ");
    for (int i = 0; i < 200; i++)
        fx_feed(&f, 'a');
    CHECK(f.ln.len == (int)sizeof f.buf - 1, "the line stops at cap - 1");
    CHECK(f.buf[f.ln.len] == '\0', "the line stays NUL terminated");
}

static void test_run(void)
{
    fixture_t f;
    int n;

    fx_init(&f, "> ");
    fx_script(&f, "hi\n");
    n = sh_line_run(&f.ln);
    fx_sync(&f);
    CHECK(n == 2, "run returns the accepted length");
    check_text(&f, "hi", "run keeps the accepted line");
    check_row(&f, 0, "> hi", "run draws the line");

    fx_init(&f, "> ");
    fx_script(&f, "abc");
    f.in[f.in_len++] = (unsigned char)CTRL('C');
    n = sh_line_run(&f.ln);
    fx_sync(&f);
    CHECK(n == 0, "a cancelled line returns 0");
    CHECK(f.ln.len == 0, "a cancelled line is dropped");
    CHECK(strstr(f.out, "^C\n") != NULL, "Ctrl-C prints ^C and a newline");

    fx_init(&f, "> ");
    fx_script(&f, "");
    f.in[f.in_len++] = (unsigned char)CTRL('D');
    n = sh_line_run(&f.ln);
    CHECK(n == SH_LINE_RUN_EOF, "Ctrl-D on an empty line ends the run");

    fx_init(&f, "> ");
    f.in[f.in_len++] = (unsigned char)CTRL('Z');
    n = sh_line_run(&f.ln);
    CHECK(n == SH_LINE_RUN_EOF, "Ctrl-Z then EOF ends the run");
    CHECK(f.stop_count == 1, "Ctrl-Z forwards the stop once");
}

/* Run every editor case; non-zero when any check failed. */
int main(void)
{
    test_basic_editing();
    test_home_end_variants();
    test_delete_backspace();
    test_delete_key();
    test_ctrl_motion();
    test_kill_yank();
    test_kill_word_merge();
    test_kill_ring_slots();
    test_transpose();
    test_ctrl_d();
    test_ctrl_l();
    test_ctrl_c();
    test_history();
    test_winsize();
    test_buffer_bound();
    test_run();

    if (failures)
    {
        printf("%d line editor checks FAILED\n", failures);
        return 1;
    }
    printf("line editor: all checks passed\n");
    return 0;
}
