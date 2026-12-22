// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * Host test: libtty ANSI/VT100 screen model (plan 00 T3).
 *
 * Compiles the real libs/libtty sources against the in-tree headers and
 * checks the output path end to end: OPOST conversion, the CSI/OSC parser,
 * cursor movement, ED/EL, SGR attributes, save/restore, cursor visibility,
 * full-screen scrolling, malformed/incomplete sequences (consumed, never
 * printed) and screen resizing.  The expected cell matrices are written as
 * literal rows, so every case is a golden screen comparison.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <termios.h>
#include <tty.h>

/*
 * The tty is driven directly, with no fd carrier: input bytes go through
 * tty_write() and both the screen model and the recorded device output are
 * observed.  The test uses tty_destroy() between cases so every screen is
 * released.
 */

static int failures;

#define CHECK(desc, cond)                                                      \
    do                                                                         \
    {                                                                          \
        if (cond)                                                              \
            printf("  ok   %s\n", desc);                                       \
        else                                                                   \
        {                                                                      \
            printf("  FAIL %s\n", desc);                                       \
            failures++;                                                        \
        }                                                                      \
    } while (0)

static tty_t t;

/* Output sink that records what the tty drains into it. */
static unsigned char captured[8192];
static size_t        captured_len;

static int capture_write(void *ctx, const void *buf, size_t len)
{
    (void)ctx;
    if (captured_len + len > sizeof captured)
        len = sizeof captured - captured_len;
    memcpy(captured + captured_len, buf, len);
    captured_len += len;
    return (int)len;
}

/* Fresh terminal of @rows x @cols. */
static void setup(unsigned rows, unsigned cols)
{
    tty_destroy(&t);
    CHECK("tty_init succeeds", tty_init(&t, rows, cols) == 0);
    captured_len = 0;
    tty_set_output(&t, capture_write, NULL);
}

/* Replace the output flags (OPOST and friends). */
static void set_oflag(tcflag_t flags)
{
    struct termios tio;

    tty_getattr(&t, &tio);
    tio.c_oflag = flags;
    CHECK("the output flags are accepted", tty_setattr(&t, &tio, TCSANOW) == 0);
}

/* Feed output bytes; a short write would invalidate every later check. */
static void feed(const void *buf, size_t n)
{
    const int r = tty_write(&t, buf, n);

    if (r != (int)n)
    {
        printf("  FAIL tty_write(%zu) returned %d\n", n, r);
        failures++;
    }
}

static void feed_str(const char *s)
{
    feed(s, strlen(s));
}

static tty_cell_t cell_at(unsigned row, unsigned col)
{
    tty_cell_t c = {0, 0};

    if (tty_get_cell(&t, row, col, &c) != 0)
    {
        printf("  FAIL cell (%u,%u) is outside the screen\n", row, col);
        failures++;
    }
    return c;
}

static unsigned char cell_ch(unsigned row, unsigned col)
{
    return (unsigned char)cell_at(row, col).ch;
}

static uint16_t cell_attr(unsigned row, unsigned col)
{
    return cell_at(row, col).attr;
}

static unsigned fg_of(uint16_t attr)
{
    return (attr & TTY_ATTR_FG_MASK) >> TTY_ATTR_FG_SHIFT;
}

static unsigned bg_of(uint16_t attr)
{
    return (attr & TTY_ATTR_BG_MASK) >> TTY_ATTR_BG_SHIFT;
}

static void expect_cursor(const char *desc, unsigned row, unsigned col)
{
    const tty_screen_t *s = tty_get_screen(&t);

    CHECK(desc, s && s->row == row && s->col == col);
}

static void expect_row(const char *desc, unsigned row, const char *want)
{
    const tty_screen_t *s = tty_get_screen(&t);
    unsigned            c;
    int                 ok = 1;

    if (!s || strlen(want) != s->cols)
        ok = 0;
    else
        for (c = 0; c < s->cols; c++)
            if (cell_ch(row, c) != (unsigned char)want[c])
                ok = 0;
    CHECK(desc, ok);
}

/* Compare every cell of the matrix with the literal golden rows. */
static void expect_screen(const char *desc, const char *const *rows)
{
    const tty_screen_t *s = tty_get_screen(&t);
    unsigned            r;
    unsigned            c;
    int                 ok = 1;

    if (!s)
        ok = 0;
    else
        for (r = 0; r < s->rows; r++)
        {
            if (strlen(rows[r]) != s->cols)
                ok = 0;
            else
                for (c = 0; c < s->cols; c++)
                    if (cell_ch(r, c) != (unsigned char)rows[r][c])
                        ok = 0;
        }
    CHECK(desc, ok);
}

/* Drain and compare the recorded device output. */
static void expect_output(const char *desc, const void *want, size_t n)
{
    tty_drain(&t);
    CHECK(desc,
          captured_len == n && (n == 0 || memcmp(captured, want, n) == 0));
    captured_len = 0;
}

static void test_defaults(void)
{
    const tty_screen_t *s;

    printf("defaults:\n");

    setup(3, 5);
    s = tty_get_screen(&t);
    CHECK("the screen matches the window", s && s->rows == 3 && s->cols == 5);
    CHECK("the cursor starts at the origin", s->row == 0 && s->col == 0);
    CHECK("the cursor starts visible", s->cursor_visible == 1);
    CHECK("the pen starts at the default", s->attr == 0);
    CHECK("the screen starts blank",
          cell_ch(0, 0) == ' ' && cell_ch(2, 4) == ' ');
    CHECK("tty_get_cell rejects out-of-range coordinates",
          tty_get_cell(&t, 3, 0, &(tty_cell_t){0}) == -EINVAL);
    CHECK("tty_get_cell rejects NULL output",
          tty_get_cell(&t, 0, 0, NULL) == -EINVAL);
    CHECK("tty_get_screen rejects NULL", tty_get_screen(NULL) == NULL);
}

static void test_print_wrap(void)
{
    static const char *const filled[] = {"abcde", "fghij", "k    "};
    static const char *const after_cr[] = {"abcde", "fghij", "X    "};

    printf("printing and deferred wrap:\n");

    setup(3, 5);
    set_oflag(0);
    feed_str("abcde");
    expect_row("a full row is written", 0, "abcde");
    expect_cursor("the cursor stays in the last column", 0, 4);
    CHECK("wrap is pending after the last column",
          tty_get_screen(&t)->wrap_pending == 1);

    feed_str("fghijk");
    expect_screen("the next byte wraps and fills the next rows", filled);
    expect_cursor("after wrapping the cursor is past the origin", 2, 1);

    feed_str("\rX");
    expect_screen("CR cancels the pending wrap", after_cr);
    expect_cursor("CR returns to the start of the row", 2, 1);
}

static void test_controls(void)
{
    static const char *const rows[] = {"ab   ", "  cd ", "     "};

    printf("control characters:\n");

    setup(3, 5);
    set_oflag(0);
    feed_str("ab\ncd");
    expect_screen("LF moves down and keeps the column", rows);
    expect_cursor("after cd", 1, 4);

    feed_str("\r\r\r");
    expect_cursor("CR clamps at column 0", 1, 0);
    feed_str("\b\b");
    expect_cursor("BS clamps at column 0", 1, 0);

    setup(3, 10);
    set_oflag(0);
    feed_str("a\tb");
    CHECK("TAB advances to the next 8-column stop", cell_ch(0, 8) == 'b');
    feed_str("\tX");
    CHECK("TAB clamps to the last column", cell_ch(0, 9) == 'X');

    feed_str("\a");
    expect_cursor("BEL has no visible effect", 0, 9);
}

static void test_scroll(void)
{
    printf("scrolling:\n");

    setup(2, 3);
    set_oflag(0);
    feed_str("abc\r\ndef");
    expect_row("the first row", 0, "abc");
    expect_row("the second row", 1, "def");

    feed_str("\n");
    expect_row("LF at the bottom scrolls the screen", 0, "def");
    expect_row("the vacated row is blank", 1, "   ");

    feed_str("X");
    expect_row("writing continues after the scroll", 1, "  X");
}

static void test_cursor_csi(void)
{
    printf("CSI cursor movement:\n");

    setup(5, 10);
    set_oflag(0);

    feed_str("\x1b[3;4H");
    expect_cursor("CUP is 1-based", 2, 3);
    feed_str("\x1b[10A");
    expect_cursor("CUU clamps at the top", 0, 3);
    feed_str("\x1b[2B");
    expect_cursor("CUD moves down", 2, 3);
    feed_str("\x1b[99B");
    expect_cursor("CUD clamps at the bottom", 4, 3);
    feed_str("\x1b[5C");
    expect_cursor("CUF moves right", 4, 8);
    feed_str("\x1b[99C");
    expect_cursor("CUF clamps at the right edge", 4, 9);
    feed_str("\x1b[3D");
    expect_cursor("CUB moves left", 4, 6);
    feed_str("\x1b[99D");
    expect_cursor("CUB clamps at column 0", 4, 0);

    feed_str("\x1b[3;6H\x1b[E");
    expect_cursor("CNL goes to the next line", 3, 0);
    feed_str("\x1b[2F");
    expect_cursor("CPL goes to the previous line", 1, 0);
    feed_str("\x1b[7G");
    expect_cursor("CHA is 1-based", 1, 6);
    feed_str("\x1b[99G");
    expect_cursor("CHA clamps", 1, 9);

    feed_str("\x1b[;H");
    expect_cursor("CUP with empty parameters homes", 0, 0);
    feed_str("\x1b[4;5f");
    expect_cursor("HVP is CUP", 3, 4);
    feed_str("\x1b[0;0H");
    expect_cursor("zero parameters mean 1", 0, 0);
    feed_str("\x1b[2;2H\x1b[A");
    expect_cursor("CUU defaults to one row", 0, 1);
}

static void test_erase(void)
{
    printf("ED/EL:\n");

    setup(3, 4);
    set_oflag(0);
    feed_str("abcd\r\nefgh\r\nijkl");
    feed_str("\x1b[2;2H\x1b[J");
    expect_row("ED(0) keeps the part before the cursor", 0, "abcd");
    expect_row("ED(0) erases from the cursor to the end", 1, "e   ");
    expect_row("ED(0) blanks the following rows", 2, "    ");
    expect_cursor("ED(0) does not move the cursor", 1, 1);

    setup(3, 4);
    set_oflag(0);
    feed_str("abcd\r\nefgh\r\nijkl");
    feed_str("\x1b[2;2H\x1b[1J");
    expect_row("ED(1) blanks the leading rows", 0, "    ");
    expect_row("ED(1) erases up to the cursor", 1, "  gh");
    expect_row("ED(1) keeps the rows after the cursor", 2, "ijkl");

    feed_str("\x1b[2J");
    expect_row("ED(2) blanks the first row", 0, "    ");
    expect_row("ED(2) blanks the last row", 2, "    ");
    expect_cursor("ED(2) keeps the cursor", 1, 1);

    setup(3, 6);
    set_oflag(0);
    feed_str("abcdef\r\nghijkl\r\nmnopqr");
    feed_str("\x1b[2;3H\x1b[K");
    expect_row("EL(0) erases to the end of the line", 1, "gh    ");
    expect_row("EL(0) leaves the previous row", 0, "abcdef");

    setup(3, 6);
    set_oflag(0);
    feed_str("abcdef\r\nghijkl\r\nmnopqr");
    feed_str("\x1b[2;3H\x1b[1K");
    expect_row("EL(1) erases from the start through the cursor", 1,
               "   jkl");
    expect_row("EL(1) leaves the next row", 2, "mnopqr");

    feed_str("\x1b[2;3H\x1b[2K");
    expect_row("EL(2) blanks the whole line", 1, "      ");
    expect_row("EL(2) leaves other rows", 2, "mnopqr");
}

static void test_sgr(void)
{
    printf("SGR:\n");

    setup(3, 16);
    set_oflag(0);

    feed_str("A");
    CHECK("plain text has the default pen", cell_attr(0, 0) == 0);

    feed_str("\x1b[1mB");
    CHECK("SGR 1 is bold", cell_attr(0, 1) == TTY_ATTR_BOLD);
    feed_str("\x1b[4mC");
    CHECK("SGR 4 adds underline",
          cell_attr(0, 2) == (TTY_ATTR_BOLD | TTY_ATTR_UNDERLINE));
    feed_str("\x1b[7mD");
    CHECK("SGR 7 adds reverse",
          cell_attr(0, 3) ==
              (TTY_ATTR_BOLD | TTY_ATTR_UNDERLINE | TTY_ATTR_REVERSE));

    feed_str("\x1b[31mE");
    CHECK("SGR 31 is red foreground", fg_of(cell_attr(0, 4)) ==
                                         TTY_ATTR_COLOR(1));
    feed_str("\x1b[42mF");
    CHECK("SGR 42 is green background", bg_of(cell_attr(0, 5)) ==
                                           TTY_ATTR_COLOR(2));
    feed_str("\x1b[91mG");
    CHECK("SGR 91 is bright red foreground",
          fg_of(cell_attr(0, 6)) == TTY_ATTR_COLOR(9));
    feed_str("\x1b[104mH");
    CHECK("SGR 104 is bright blue background",
          bg_of(cell_attr(0, 7)) == TTY_ATTR_COLOR(12));

    feed_str("\x1b[0mI");
    CHECK("SGR 0 resets the pen", cell_attr(0, 8) == 0);

    feed_str("\x1b[1;4;33;44mJ");
    CHECK("combined SGR parameters",
          cell_attr(0, 9) ==
              (TTY_ATTR_BOLD | TTY_ATTR_UNDERLINE |
               (TTY_ATTR_COLOR(3) << TTY_ATTR_FG_SHIFT) |
               (TTY_ATTR_COLOR(4) << TTY_ATTR_BG_SHIFT)));

    feed_str("\x1b[22;24;27;39;49mK");
    CHECK("the SGR off codes clear the pen", cell_attr(0, 10) == 0);
    feed_str("\x1b[5m" "L");
    CHECK("an unsupported SGR code is ignored", cell_attr(0, 11) == 0);
    feed_str("\x1b[1m\x1b[mM");
    CHECK("bare CSI m resets", cell_attr(0, 12) == 0);
    feed_str("\x1b[38;5;1mN");
    CHECK("extended color arguments are not misread",
          cell_attr(0, 13) == 0);
    feed_str("\x1b[?1mO");
    CHECK("a private SGR is ignored", cell_attr(0, 14) == 0);

    CHECK("earlier cells keep their own attributes",
          cell_attr(0, 1) == TTY_ATTR_BOLD);
}

static void test_save_restore(void)
{
    printf("save/restore cursor:\n");

    setup(5, 10);
    set_oflag(0);

    feed_str("\x1b[3;4H\x1b[31m\x1b[s");
    feed_str("\x1b[1;1H\x1b[32mX");
    CHECK("the moved cursor wrote with the new pen",
          fg_of(cell_attr(0, 0)) == TTY_ATTR_COLOR(2));

    feed_str("\x1b[u");
    expect_cursor("CSI u restores the position", 2, 3);
    feed_str("Y");
    CHECK("CSI u restores the pen",
          fg_of(cell_attr(2, 3)) == TTY_ATTR_COLOR(1));
}

static void test_visibility(void)
{
    const tty_screen_t *s;

    printf("cursor visibility:\n");

    setup(3, 5);
    s = tty_get_screen(&t);
    CHECK("visible by default", s->cursor_visible == 1);
    feed_str("\x1b[?25l");
    CHECK("?25l hides the cursor", s->cursor_visible == 0);
    feed_str("\x1b[?25h");
    CHECK("?25h shows the cursor", s->cursor_visible == 1);
    feed_str("\x1b[?1h");
    CHECK("other private modes are ignored", s->cursor_visible == 1);
    feed_str("\x1b[25l");
    CHECK("a non-private 25l is ignored", s->cursor_visible == 1);
}

static void test_malformed(void)
{
    static const char *const blank[] = {"        ", "        ", "        "};

    printf("malformed and incomplete sequences:\n");

    setup(3, 8);
    set_oflag(0);

    feed_str("\x1b[");
    expect_screen("an incomplete CSI prints nothing", blank);
    feed_str("12");
    expect_screen("a CSI without a final byte prints nothing", blank);
    feed_str("\x1b[");
    expect_screen("a new ESC restarts the sequence", blank);
    feed_str("X");
    expect_screen("an unknown final is consumed", blank);

    feed_str("\x1b[99999999999999999999X");
    expect_screen("an oversized parameter is consumed", blank);
    feed_str("\x1b[1;2;3;4;5;6;7;8;9;10;11;12;13;14;15;16;17m");
    expect_screen("too many SGR parameters are ignored", blank);

    feed_str("\x1b[?2;3X");
    expect_screen("an unknown private CSI is consumed", blank);
    feed_str("\x1b[2$X");
    expect_screen("an intermediate byte is consumed", blank);

    feed_str("\x1bZ");
    expect_screen("an unknown two-byte escape is consumed", blank);
    feed_str("\x1b(B");
    expect_screen("a charset-select escape is consumed", blank);

    feed_str("\x1b]0;title");
    expect_screen("an incomplete OSC prints nothing", blank);
    feed_str("\x07");
    expect_screen("BEL ends the OSC", blank);

    feed_str("\x1b]2;title\x1b\\");
    expect_screen("ST ends the OSC", blank);

    feed_str("\x1b]0;incomplete");
    feed_str("rest\x07");
    expect_screen("the OSC payload is consumed across writes", blank);

    feed_str("ok");
    expect_row("text after the sequences prints", 0, "ok      ");

    feed_str("\x1b[31");
    feed_str("mX");
    CHECK("an incomplete SGR completes across writes",
          fg_of(cell_attr(0, 2)) == TTY_ATTR_COLOR(1));

    feed_str("\x1b[2J");
    expect_screen("a valid sequence still works afterwards", blank);

    setup(3, 8);
    set_oflag(0);
    feed_str("\x1b[31mX");
    tty_drain(&t);
    CHECK("ANSI bytes are still forwarded to the device",
          captured_len == 6 && memcmp(captured, "\x1b[31mX", 6) == 0);
}

static void test_opost(void)
{
    printf("OPOST:\n");

    setup(3, 10);
    set_oflag(0);
    feed_str("a\nb\r");
    expect_output("OPOST off: the bytes are unchanged", "a\nb\r", 4);
    expect_cursor("OPOST off: LF keeps the column, CR returns", 1, 0);

    setup(3, 10);
    set_oflag(OPOST);
    feed_str("a\nb\r");
    expect_output("OPOST alone does not remap NL", "a\nb\r", 4);

    setup(3, 10);
    set_oflag(OPOST | ONLCR);
    feed_str("a\nb");
    expect_output("ONLCR maps NL to CR-NL", "a\r\nb", 4);
    expect_cursor("ONLCR returns to column 0", 1, 1);

    setup(3, 10);
    set_oflag(OPOST | OCRNL);
    feed_str("a\rb");
    expect_output("OCRNL maps CR to NL", "a\nb", 3);
    expect_cursor("OCRNL keeps the column", 1, 2);

    setup(3, 10);
    set_oflag(OPOST | OCRNL | ONLCR);
    feed_str("a\r");
    expect_output("OCRNL then ONLCR", "a\r\n", 3);
    expect_cursor("and the cursor returns", 1, 0);

    setup(3, 10);
    set_oflag(OPOST | ONOCR);
    feed_str("\r");
    expect_output("ONOCR drops CR at column 0", "", 0);
    feed_str("x\r");
    expect_output("ONOCR keeps CR past column 0", "x\r", 2);
    expect_cursor("the kept CR returns to column 0", 0, 0);

    setup(3, 10);
    set_oflag(OPOST | ONOCR | ONLRET);
    feed_str("abc\n\r");
    expect_output("ONLRET makes NL reset the column", "abc\n", 4);
    expect_cursor("so the following CR is suppressed", 1, 3);

    setup(3, 10);
    set_oflag(OPOST | ONOCR);
    feed_str("abc\n\r");
    expect_output("without ONLRET the CR is kept", "abc\n\r", 5);
    expect_cursor("and it returns to column 0", 1, 0);

    setup(3, 10);
    set_oflag(OPOST | ONLCR);
    feed_str("\x1b[31mX\n");
    expect_output("escape sequences pass OPOST unchanged",
                  "\x1b[31mX\r\n", 8);
    CHECK("and the model applies them",
          fg_of(cell_attr(0, 0)) == TTY_ATTR_COLOR(1));
}

static void test_resize(void)
{
    printf("screen resize:\n");

    setup(3, 5);
    set_oflag(0);
    feed_str("abcde");
    feed_str("fgh");

    CHECK("tty_set_size grows", tty_set_size(&t, 5, 10) == 0);
    CHECK("the window size follows", t.ws.ws_row == 5 && t.ws.ws_col == 10);
    expect_row("the first row survives growth", 0, "abcde     ");
    expect_row("the second row survives growth", 1, "fgh       ");
    expect_cursor("the cursor is unchanged", 1, 3);

    feed_str("ij");
    expect_row("writing continues in the wider row", 1, "fghij     ");

    CHECK("tty_set_size shrinks", tty_set_size(&t, 2, 3) == 0);
    expect_row("the overlap survives shrinking", 0, "abc");
    expect_row("the second row is truncated", 1, "fgh");
    expect_cursor("the cursor is clamped", 1, 2);
    CHECK("tty_set_size rejects zero rows", tty_set_size(&t, 0, 3) == -EINVAL);
}

static void test_lifetime(void)
{
    printf("lifetime:\n");

    setup(2, 2);
    tty_set_output(&t, NULL, NULL);
    CHECK("the model works without a device sink", tty_write(&t, "hi", 2) == 2);
    expect_row("and the screen still updates", 0, "hi");

    tty_destroy(&t);
    CHECK("destroy releases the matrix",
          tty_get_screen(&t)->cells == NULL);
    tty_destroy(&t);
    CHECK("destroy is idempotent", tty_get_screen(&t)->cells == NULL);
    CHECK("tty_init works after destroy", tty_init(&t, 4, 6) == 0);
    CHECK("the new screen is 4x6",
          tty_get_screen(&t)->rows == 4 && tty_get_screen(&t)->cols == 6);
    tty_destroy(&t);
}

/* Run every group; any failed check fails the process. */
int main(void)
{
    test_defaults();
    test_print_wrap();
    test_controls();
    test_scroll();
    test_cursor_csi();
    test_erase();
    test_sgr();
    test_save_restore();
    test_visibility();
    test_malformed();
    test_opost();
    test_resize();
    test_lifetime();

    printf("\n%s\n", failures ? "FAILED" : "all vt100 checks passed");
    return failures ? 1 : 0;
}
