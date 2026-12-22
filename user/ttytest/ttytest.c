// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/ttytest/ttytest.c - guest terminal test (plan 00 T5).
 *
 * Two halves, both real:
 *
 *   1. The console tty owned by consrv, reached through fd 0/1 with
 *      tcgetattr/tcsetattr/TIOCGWINSZ/TIOCSWINSZ.  This half is
 *      interactive: it switches the console to canonical mode and reads a
 *      line typed by the user (or the boot test harness), then to raw mode
 *      and reads single bytes.  The line discipline, echo and the control
 *      protocol all run in consrv, not here.
 *   2. A local libtty instance for the parts that need no human: canonical
 *      erase, echo, raw reads, line wrapping on the screen model and key
 *      decoding.
 *
 * Run it on a console; the boot test drives it through QEMU.
 */
#include <console.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <tty.h>
#include <unistd.h>

static int g_pass;
static int g_fail;

static void check(int ok, const char *what)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (ok)
        g_pass++;
    else
        g_fail++;
}

/* ---------------------------------------------------------------- */
/* Local libtty instance                                             */

static char   g_cap[1024];
static size_t g_cap_len;

static int cap_sink(void *ctx, const void *buf, size_t len)
{
    (void)ctx;
    if (g_cap_len + len > sizeof g_cap)
        len = sizeof g_cap - g_cap_len;
    memcpy(g_cap + g_cap_len, buf, len);
    g_cap_len += len;
    return (int)len;
}

static int cap_contains(const char *needle, size_t n)
{
    if (n == 0 || n > g_cap_len)
        return 0;
    for (size_t i = 0; i + n <= g_cap_len; i++)
        if (memcmp(g_cap + i, needle, n) == 0)
            return 1;
    return 0;
}

/* struct tty is large (queues, canonical buffer, screen model): keep the
 * instances off the stack. */
static tty_t g_local;
static tty_t g_wrap;

static void local_tests(void)
{
    tty_t *t = &g_local;
    struct termios tio;
    tty_cell_t cell;
    tty_key_t key;
    char line[32];
    int n;

    check(tty_init(t, 4, 10) == 0, "local: init 4x10");
    tty_set_output(t, cap_sink, NULL);

    (void)tty_getattr(t, &tio);
    tio.c_lflag |= ICANON | ECHO | ECHOE;
    tio.c_iflag |= ICRNL;
    (void)tty_setattr(t, &tio, TCSANOW);

    g_cap_len = 0;
    (void)tty_input(t, "helo\x7flo\n", 9);
    n = tty_read(t, line, sizeof line);
    (void)tty_drain(t);
    check(n == 6 && memcmp(line, "hello\n", 6) == 0,
          "local: canonical ERASE and line commit");
    check(cap_contains("\b \b", 3), "local: ECHOE erases on the output path");

    tio.c_lflag &= ~ICANON;
    (void)tty_setattr(t, &tio, TCSANOW);
    (void)tty_input(t, "z", 1);
    n = tty_read(t, line, sizeof line);
    check(n == 1 && line[0] == 'z', "local: raw read returns the byte");

    /* 25 characters on a fresh 10-column screen: two full rows and 5 cells. */
    {
        tty_t *w = &g_wrap;

        check(tty_init(w, 4, 10) == 0, "local: fresh 4x10 for wrapping");
        (void)tty_write(w, "aaaaaaaaaaaaaaaaaaaaaaaaa", 25);
        check(tty_get_cell(w, 0, 9, &cell) == 0 && cell.ch == 'a',
              "local: first row filled");
        check(tty_get_cell(w, 2, 4, &cell) == 0 && cell.ch == 'a',
              "local: wrap puts the 25th character on row 2");
        check(tty_get_cell(w, 2, 5, &cell) == 0 && cell.ch == ' ',
              "local: wrap stops at the last character");
        tty_destroy(w);
    }

    tio.c_oflag |= OPOST | ONLCR;
    (void)tty_setattr(t, &tio, TCSANOW);
    (void)tty_drain(t); /* flush the raw echo left by the previous check */
    g_cap_len = 0;
    (void)tty_write(t, "x\n", 2);
    (void)tty_drain(t);
    check(g_cap_len == 3 && g_cap[0] == 'x' && g_cap[1] == '\r' &&
              g_cap[2] == '\n',
          "local: OPOST/ONLCR expands the newline");

    (void)tty_input(t, "\x1b[A", 3);
    check(tty_key_read(t, &key) == 0 && key == TTY_KEY_UP,
          "local: ESC [ A decodes as UP");

    {
        struct winsize ws;
        int ok;

        ws.ws_row = 30;
        ws.ws_col = 100;
        ws.ws_xpixel = 800;
        ws.ws_ypixel = 600;
        ok = tty_ioctl(t, TIOCSWINSZ, &ws) == 0;
        memset(&ws, 0, sizeof ws);
        ok = ok && tty_ioctl(t, TIOCGWINSZ, &ws) == 0 && ws.ws_row == 30 &&
             ws.ws_col == 100 && ws.ws_xpixel == 800 && ws.ws_ypixel == 600;
        check(ok, "local: winsize round-trip");
    }

    tty_destroy(t);
}

/* ---------------------------------------------------------------- */
/* The console tty owned by consrv                                   */

static void prompt(const char *s)
{
    (void)write(1, s, strlen(s));
}

/* Read one byte at a time: consrv delivers console input one message per
 * byte, so a larger read would stop at the first message anyway. */
static int read_line(char *buf, int cap)
{
    int n = 0;

    while (n < cap - 1)
    {
        char c;

        if (read(0, &c, 1) != 1)
            return -1;
        buf[n++] = c;
        if (c == '\n')
            break;
    }
    buf[n] = '\0';
    return n;
}

static int read_byte(char *c)
{
    return read(0, c, 1) == 1 ? 0 : -1;
}

static void console_tests(void)
{
    struct termios saved, tio;
    struct winsize ws_saved, ws;
    char line[64];
    char c;
    int n;

    if (tcgetattr(0, &saved) < 0)
    {
        check(0, "console: tcgetattr(0)");
        return;
    }
    check(1, "console: tcgetattr(0)");

    if (tcgetattr(0, &tio) == 0 &&
        memcmp(&tio, &saved, sizeof tio) == 0)
        check(1, "console: attributes are stable across reads");
    else
        check(0, "console: attributes are stable across reads");

    memset(&ws_saved, 0, sizeof ws_saved);
    if (ioctl(0, TIOCGWINSZ, &ws_saved) == 0 && ws_saved.ws_row &&
        ws_saved.ws_col)
        check(1, "console: TIOCGWINSZ reports a window");
    else
        check(0, "console: TIOCGWINSZ reports a window");

    /* Canonical mode with echo: consrv edits the line (ERASE) and echoes. */
    tio = saved;
    tio.c_lflag |= ICANON | ECHO | ECHOE | ECHOCTL;
    tio.c_iflag |= ICRNL;
    tio.c_cc[VMIN] = 1;
    tio.c_cc[VTIME] = 0;
    if (tcsetattr(0, TCSAFLUSH, &tio) < 0)
    {
        check(0, "console: enter canonical mode");
        return;
    }
    check(1, "console: enter canonical mode");

    prompt("ttytest: canonical> ");
    n = read_line(line, sizeof line);
    check(n >= 1 && strcmp(line, "hello\n") == 0,
          "console: canonical line with ERASE");

    /* Raw mode: one byte at a time, no line editing. */
    tio.c_lflag &= ~(ICANON | ECHO | ECHOE | ECHOCTL | ISIG);
    tio.c_oflag &= ~OPOST;
    tio.c_cc[VMIN] = 1;
    tio.c_cc[VTIME] = 0;
    if (tcsetattr(0, TCSAFLUSH, &tio) < 0)
    {
        check(0, "console: enter raw mode");
        (void)tcsetattr(0, TCSANOW, &saved);
        return;
    }
    check(1, "console: enter raw mode");

    prompt("ttytest: raw> ");
    check(read_byte(&c) == 0 && c == 'R', "console: raw read R");
    check(read_byte(&c) == 0 && c == 'S', "console: raw read S");

    /* Window size round-trip through consrv. */
    ws = ws_saved;
    ws.ws_row = 30;
    ws.ws_col = 100;
    if (ioctl(0, TIOCSWINSZ, &ws) == 0 &&
        ioctl(0, TIOCGWINSZ, &ws) == 0 && ws.ws_row == 30 && ws.ws_col == 100)
        check(1, "console: winsize round-trip");
    else
        check(0, "console: winsize round-trip");
    (void)ioctl(0, TIOCSWINSZ, &ws_saved);

    if (tcsetattr(0, TCSANOW, &saved) == 0)
        check(1, "console: restore the original attributes");
    else
        check(0, "console: restore the original attributes");
}

int main(void)
{
    local_tests();
    console_tests();

    printf("ttytest: %d passed, %d failed\n", g_pass, g_fail);
    printf("TTYTEST RESULT: %s\n", g_fail == 0 ? "PASS" : "FAIL");
    return g_fail == 0 ? 0 : 1;
}
