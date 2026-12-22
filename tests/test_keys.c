// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * Host test: libtty key decoding, winsize and poll wakeups (plan 00 T4).
 *
 * Compiles the real libs/libtty sources against the in-tree headers and
 * drives:
 *
 *   - every normalized key (byte keys, arrows, Home/End, Insert/Delete,
 *     PageUp/PageDown, F1-F12) and the ESC/CSI/SS3 sequences that produce
 *     them,
 *   - split sequences fed one byte at a time across reads,
 *   - the 50 ms ESC ambiguity boundary against a fake clock, including a
 *     continuation inside the window and a byte after it,
 *   - ordinary ESC, unknown sequences and aborted sequences: no ordinary
 *     byte is ever swallowed,
 *   - TIOCGWINSZ/TIOCSWINSZ, SIGWINCH on a real change only, and the poll
 *     waiter queue waking on input and on resize.
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

#include <termios.h>
#include <tty.h>

/*
 * The tty is driven directly, with no fd carrier: bytes go through
 * tty_input(), keys come back from tty_key_read(), a fake clock measures
 * the ESC window and the signal hook records SIGWINCH.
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

/* Output sink: libtty always has one, the tests here do not inspect echo. */
static int capture_write(void *ctx, const void *buf, size_t len)
{
    (void)ctx;
    (void)buf;
    return (int)len;
}

/* ISIG/SIGWINCH hook: records what libtty asked the kernel to send. */
static int recorded[16];
static int recorded_count;

static void record_signal(void *ctx, int sig)
{
    (void)ctx;
    if (recorded_count < 16)
        recorded[recorded_count] = sig;
    recorded_count++;
}

/* Deterministic monotonic clock for the ESC timeout. */
static uint64_t fake_now;

static uint64_t fake_clock(void *ctx)
{
    (void)ctx;
    return fake_now;
}

/* Poll waiter callback. */
static int   wake_count;
static short wake_revents;

static void record_wake(void *ctx, short revents)
{
    (void)ctx;
    wake_count++;
    wake_revents = revents;
}

static void setup(tty_t *t)
{
    recorded_count = 0;
    fake_now = 0;
    wake_count = 0;
    wake_revents = 0;
    (void)tty_init(t, 24, 80);
    tty_set_output(t, capture_write, NULL);
    tty_set_clock(t, fake_clock, NULL);
    tty_set_signal(t, record_signal, NULL);
}

/* Key decoding is byte-oriented: raw mode keeps the discipline out of
 * the way (no ICANON buffering, no ECHO, no ISIG stealing ^C). */
static void raw_mode(tty_t *t)
{
    struct termios tio;

    tty_getattr(t, &tio);
    tio.c_lflag &= ~(ICANON | ECHO | ISIG);
    tio.c_cc[VMIN] = 1;
    tio.c_cc[VTIME] = 0;
    (void)tty_setattr(t, &tio, TCSANOW);
}

static void feed(tty_t *t, const void *buf, size_t n)
{
    (void)tty_input(t, buf, n);
}

static void feed_str(tty_t *t, const char *s)
{
    feed(t, s, strlen(s));
}

static void expect_key(tty_t *t, const char *desc, tty_key_t want)
{
    tty_key_t got = TTY_KEY_UNKNOWN;
    int       r = tty_key_read(t, &got);

    if (r == 0 && got == want)
        printf("  ok   %s\n", desc);
    else
    {
        printf("  FAIL %s (got %d, want %d, r=%d)\n", desc, (int)got,
               (int)want, r);
        failures++;
    }
}

static void expect_no_key(tty_t *t, const char *desc)
{
    tty_key_t got;

    CHECK(desc, tty_key_read(t, &got) == -EAGAIN);
}

/* Feed a printable sequence and expect one key; the ESC is spelled out
 * in the description as ESC and control bytes as ^X. */
static void expect_seq(tty_t *t, const char *seq, tty_key_t want)
{
    char   desc[80];
    size_t i;
    size_t n = 0;

    desc[n++] = 's';
    desc[n++] = 'e';
    desc[n++] = 'q';
    desc[n++] = ' ';
    for (i = 0; seq[i] && n + 5 < sizeof desc; i++)
    {
        unsigned char c = (unsigned char)seq[i];

        if (c == 0x1b)
        {
            desc[n++] = 'E';
            desc[n++] = 'S';
            desc[n++] = 'C';
        }
        else if (c < 0x20 || c == 0x7f)
        {
            desc[n++] = '^';
            desc[n++] = (char)(c == 0x7f ? '?' : c + 0x40);
        }
        else
            desc[n++] = (char)c;
    }
    desc[n] = '\0';

    feed_str(t, seq);
    expect_key(t, desc, want);
}

static void test_byte_keys(void)
{
    tty_t t;

    printf("byte keys:\n");
    setup(&t);
    raw_mode(&t);

    feed_str(&t, "a");
    expect_key(&t, "'a' is CHAR('a')", TTY_KEY_CHAR('a'));
    feed_str(&t, "\n");
    expect_key(&t, "NL is ENTER", TTY_KEY_ENTER);
    feed_str(&t, "\r");
    expect_key(&t, "CR is ENTER", TTY_KEY_ENTER);
    feed_str(&t, "\t");
    expect_key(&t, "TAB is TAB", TTY_KEY_TAB);
    feed_str(&t, "\x7f");
    expect_key(&t, "DEL is BACKSPACE", TTY_KEY_BACKSPACE);
    feed_str(&t, "\x08");
    expect_key(&t, "0x08 is BACKSPACE", TTY_KEY_BACKSPACE);
    feed_str(&t, "\x01");
    expect_key(&t, "^A is CTRL('A')", TTY_KEY_CTRL('A'));
    feed_str(&t, "\x04");
    expect_key(&t, "^D is EOF", TTY_KEY_EOF);
    {
        unsigned char nul = 0;

        feed(&t, &nul, 1);
    }
    expect_key(&t, "NUL is CTRL('@')", TTY_KEY_CTRL('@'));
    feed(&t, "\xff", 1);
    expect_key(&t, "0xff is CHAR(0xff)", TTY_KEY_CHAR(0xff));
}

static void test_sequences(void)
{
    tty_t t;

    printf("escape sequences:\n");
    setup(&t);
    raw_mode(&t);

    expect_seq(&t, "\x1b[A", TTY_KEY_UP);
    expect_seq(&t, "\x1b[B", TTY_KEY_DOWN);
    expect_seq(&t, "\x1b[C", TTY_KEY_RIGHT);
    expect_seq(&t, "\x1b[D", TTY_KEY_LEFT);
    expect_seq(&t, "\x1b[H", TTY_KEY_HOME);
    expect_seq(&t, "\x1b[F", TTY_KEY_END);
    expect_seq(&t, "\x1bOA", TTY_KEY_UP);
    expect_seq(&t, "\x1bOB", TTY_KEY_DOWN);
    expect_seq(&t, "\x1bOC", TTY_KEY_RIGHT);
    expect_seq(&t, "\x1bOD", TTY_KEY_LEFT);
    expect_seq(&t, "\x1bOH", TTY_KEY_HOME);
    expect_seq(&t, "\x1bOF", TTY_KEY_END);

    expect_seq(&t, "\x1b[1~", TTY_KEY_HOME);
    expect_seq(&t, "\x1b[2~", TTY_KEY_INSERT);
    expect_seq(&t, "\x1b[3~", TTY_KEY_DELETE);
    expect_seq(&t, "\x1b[4~", TTY_KEY_END);
    expect_seq(&t, "\x1b[5~", TTY_KEY_PAGE_UP);
    expect_seq(&t, "\x1b[6~", TTY_KEY_PAGE_DOWN);

    expect_seq(&t, "\x1bOP", TTY_KEY_F1);
    expect_seq(&t, "\x1bOQ", TTY_KEY_F2);
    expect_seq(&t, "\x1bOR", TTY_KEY_F3);
    expect_seq(&t, "\x1bOS", TTY_KEY_F4);

    expect_seq(&t, "\x1b[11~", TTY_KEY_F1);
    expect_seq(&t, "\x1b[12~", TTY_KEY_F2);
    expect_seq(&t, "\x1b[13~", TTY_KEY_F3);
    expect_seq(&t, "\x1b[14~", TTY_KEY_F4);
    expect_seq(&t, "\x1b[15~", TTY_KEY_F5);
    expect_seq(&t, "\x1b[17~", TTY_KEY_F6);
    expect_seq(&t, "\x1b[18~", TTY_KEY_F7);
    expect_seq(&t, "\x1b[19~", TTY_KEY_F8);
    expect_seq(&t, "\x1b[20~", TTY_KEY_F9);
    expect_seq(&t, "\x1b[21~", TTY_KEY_F10);
    expect_seq(&t, "\x1b[23~", TTY_KEY_F11);
    expect_seq(&t, "\x1b[24~", TTY_KEY_F12);

    /* Modifier parameters are consumed and the base key is reported. */
    expect_seq(&t, "\x1b[1;5A", TTY_KEY_UP);
    expect_seq(&t, "\x1b[1;2H", TTY_KEY_HOME);
    expect_seq(&t, "\x1b[3;3~", TTY_KEY_DELETE);
}

static void test_split(void)
{
    tty_t t;

    printf("split sequences:\n");
    setup(&t);
    raw_mode(&t);

    feed_str(&t, "\x1b");
    expect_no_key(&t, "ESC alone waits for a continuation");
    feed_str(&t, "[");
    expect_no_key(&t, "ESC [ waits for the final byte");
    feed_str(&t, "A");
    expect_key(&t, "a split arrow decodes", TTY_KEY_UP);

    feed_str(&t, "\x1b");
    expect_no_key(&t, "ESC");
    feed_str(&t, "[");
    expect_no_key(&t, "ESC [");
    feed_str(&t, "1");
    expect_no_key(&t, "ESC [ 1");
    feed_str(&t, "5");
    expect_no_key(&t, "ESC [ 1 5");
    feed_str(&t, "~");
    expect_key(&t, "a split F5 decodes", TTY_KEY_F5);

    /* Every split point of a three-byte sequence. */
    feed_str(&t, "\x1b");
    expect_no_key(&t, "delete: ESC");
    feed_str(&t, "[3");
    expect_no_key(&t, "delete: ESC [ 3");
    feed_str(&t, "~");
    expect_key(&t, "delete: final", TTY_KEY_DELETE);
}

static void test_escape_timeout(void)
{
    tty_t t;

    printf("ESC ambiguity (50 ms):\n");

    setup(&t);
    raw_mode(&t);
    feed_str(&t, "\x1b");
    expect_no_key(&t, "a lone ESC starts the 50 ms window");
    fake_now = 49ull * 1000000ull;
    expect_no_key(&t, "49 ms is still ambiguous");
    fake_now = 50ull * 1000000ull;
    expect_key(&t, "50 ms resolves a lone ESC", TTY_KEY_ESC);

    setup(&t);
    raw_mode(&t);
    feed_str(&t, "\x1b");
    expect_no_key(&t, "the window starts");
    fake_now = 40ull * 1000000ull;
    feed_str(&t, "[");
    expect_no_key(&t, "ESC [ inside the window stays pending");
    fake_now = 89ull * 1000000ull;
    feed_str(&t, "A");
    expect_key(&t, "a continuation restarts the window", TTY_KEY_UP);

    setup(&t);
    raw_mode(&t);
    feed_str(&t, "\x1b");
    expect_no_key(&t, "the window starts");
    fake_now = 60ull * 1000000ull;
    feed_str(&t, "[");
    expect_key(&t, "an expired ESC is reported first", TTY_KEY_ESC);
    expect_key(&t, "'[' is then an ordinary key", TTY_KEY_CHAR('['));

    setup(&t);
    raw_mode(&t);
    feed_str(&t, "\x1b[");
    expect_no_key(&t, "a CSI prefix stays pending");
    fake_now = 60ull * 1000000ull;
    expect_key(&t, "an expired CSI is UNKNOWN", TTY_KEY_UNKNOWN);
    feed_str(&t, "A");
    expect_key(&t, "its final byte is not swallowed", TTY_KEY_CHAR('A'));
}

static void test_esc_and_unknown(void)
{
    tty_t     t;
    tty_key_t k;

    printf("ESC, unknown and broken sequences:\n");

    setup(&t);
    raw_mode(&t);
    feed_str(&t, "\x1b" "x");
    expect_key(&t, "ESC before an ordinary byte is ESC", TTY_KEY_ESC);
    expect_key(&t, "the byte after ESC is not swallowed", TTY_KEY_CHAR('x'));

    setup(&t);
    raw_mode(&t);
    feed_str(&t, "\x1b\x1b");
    expect_key(&t, "ESC ESC reports the first ESC", TTY_KEY_ESC);
    expect_no_key(&t, "the second ESC starts its own window");
    fake_now = 50ull * 1000000ull;
    expect_key(&t, "the second ESC times out", TTY_KEY_ESC);

    setup(&t);
    raw_mode(&t);
    feed_str(&t, "\x1b[99~a");
    expect_key(&t, "an unknown CSI is UNKNOWN", TTY_KEY_UNKNOWN);
    expect_key(&t, "the next byte still decodes", TTY_KEY_CHAR('a'));
    feed_str(&t, "\x1b[Z");
    expect_key(&t, "an unknown final is UNKNOWN", TTY_KEY_UNKNOWN);
    feed_str(&t, "\x1bOZ");
    expect_key(&t, "an unknown SS3 is UNKNOWN", TTY_KEY_UNKNOWN);

    feed_str(&t, "\x1b[\n");
    expect_key(&t, "a control byte aborts the CSI", TTY_KEY_UNKNOWN);
    expect_key(&t, "and the newline still arrives", TTY_KEY_ENTER);

    feed_str(&t, "\x1b[1\x1b[A");
    expect_key(&t, "ESC aborts a pending CSI", TTY_KEY_UNKNOWN);
    expect_key(&t, "the new sequence decodes", TTY_KEY_UP);

    CHECK("key_read rejects NULL", tty_key_read(&t, NULL) == -EINVAL);
    CHECK("key_read reports an empty queue", tty_key_read(&t, &k) == -EAGAIN);
}

static void test_canonical(void)
{
    tty_t t;

    printf("canonical keys:\n");
    setup(&t);

    feed_str(&t, "ab\n");
    expect_key(&t, "first canonical byte", TTY_KEY_CHAR('a'));
    expect_key(&t, "second canonical byte", TTY_KEY_CHAR('b'));
    expect_key(&t, "line end", TTY_KEY_ENTER);

    feed_str(&t, "\x04"); /* VEOF on an empty line */
    expect_key(&t, "a VEOF record is EOF", TTY_KEY_EOF);
}

static void test_winsize(void)
{
    tty_t          t;
    struct winsize ws;
    struct winsize got;

    printf("winsize:\n");
    setup(&t);

    memset(&ws, 0, sizeof ws);
    CHECK("TIOCGWINSZ returns the default",
          tty_ioctl(&t, TIOCGWINSZ, &ws) == 0 && ws.ws_row == 24 &&
              ws.ws_col == 80);
    CHECK("TIOCGWINSZ rejects NULL",
          tty_ioctl(&t, TIOCGWINSZ, NULL) == -EINVAL);
    CHECK("TIOCSWINSZ rejects NULL",
          tty_ioctl(&t, TIOCSWINSZ, NULL) == -EINVAL);

    ws.ws_row = 30;
    ws.ws_col = 100;
    CHECK("TIOCSWINSZ sets the size",
          tty_ioctl(&t, TIOCSWINSZ, &ws) == 0);
    CHECK("the screen model follows", tty_get_screen(&t)->rows == 30 &&
                                         tty_get_screen(&t)->cols == 100);
    CHECK("no SIGWINCH without a foreground group", recorded_count == 0);

    CHECK("tty_set_foreground accepts a pgid",
          tty_set_foreground(&t, 42) == 0);
    CHECK("tty_set_foreground rejects a negative pgid",
          tty_set_foreground(&t, -1) == -EINVAL);

    ws.ws_xpixel = 640;
    ws.ws_ypixel = 480;
    CHECK("the same size still succeeds",
          tty_ioctl(&t, TIOCSWINSZ, &ws) == 0);
    CHECK("no SIGWINCH when rows/cols did not change", recorded_count == 0);
    CHECK("pixels are stored", tty_ioctl(&t, TIOCGWINSZ, &got) == 0 &&
                                   got.ws_xpixel == 640 &&
                                   got.ws_ypixel == 480);

    ws.ws_row = 40;
    CHECK("a real change succeeds", tty_ioctl(&t, TIOCSWINSZ, &ws) == 0);
    CHECK("SIGWINCH is recorded",
          recorded_count == 1 && recorded[0] == SIGWINCH);

    ws.ws_row = 0;
    CHECK("zero rows is EINVAL", tty_ioctl(&t, TIOCSWINSZ, &ws) == -EINVAL);
    ws.ws_row = 40;
    ws.ws_col = 0;
    CHECK("zero cols is EINVAL", tty_ioctl(&t, TIOCSWINSZ, &ws) == -EINVAL);
    CHECK("a rejected size changes nothing",
          tty_get_screen(&t)->rows == 40 && tty_get_screen(&t)->cols == 100);

    CHECK("an unchanged tty_set_size is silent",
          tty_set_size(&t, 40, 100) == 0 && recorded_count == 1);
    CHECK("tty_set_size signals a real change",
          tty_set_size(&t, 50, 120) == 0 && recorded_count == 2);
    CHECK("tty_set_size rejects zero rows",
          tty_set_size(&t, 0, 80) == -EINVAL);
}

static void test_poll(void)
{
    tty_t          t;
    tty_waiter_t   w;
    struct winsize ws;
    tty_key_t      k;

    printf("poll wakeups:\n");
    setup(&t);
    raw_mode(&t);

    CHECK("POLLIN is not ready on an empty queue",
          tty_poll(&t, TTY_POLLIN, 0) == 0);
    CHECK("POLLOUT is ready",
          (tty_poll(&t, TTY_POLLOUT, 0) & TTY_POLLOUT) != 0);

    memset(&w, 0, sizeof w);
    w.events = TTY_POLLIN;
    w.wake = record_wake;
    CHECK("register succeeds", tty_poll_register(&t, &w) == 0);
    CHECK("double registration is -EBUSY",
          tty_poll_register(&t, &w) == -EBUSY);
    feed_str(&t, "x");
    CHECK("input wakes the reader",
          wake_count == 1 && (wake_revents & TTY_POLLIN));
    CHECK("the waiter is one-shot", t.waiters == NULL);
    CHECK("POLLIN is ready now", (tty_poll(&t, TTY_POLLIN, 0) & TTY_POLLIN));

    wake_count = 0;
    memset(&w, 0, sizeof w);
    w.events = TTY_POLLOUT;
    w.wake = record_wake;
    CHECK("an output waiter registers", tty_poll_register(&t, &w) == 0);
    feed_str(&t, "y");
    CHECK("input does not wake an output waiter", wake_count == 0);
    CHECK("cancel removes it", tty_poll_cancel(&t, &w) == 0);
    CHECK("cancel again is -ENOENT", tty_poll_cancel(&t, &w) == -ENOENT);

    wake_count = 0;
    memset(&w, 0, sizeof w);
    w.events = TTY_POLLIN;
    w.wake = record_wake;
    CHECK("a resize waiter registers", tty_poll_register(&t, &w) == 0);
    ws.ws_row = 30;
    ws.ws_col = 100;
    CHECK("resize ioctl succeeds", tty_ioctl(&t, TIOCSWINSZ, &ws) == 0);
    CHECK("a resize wakes input readers",
          wake_count == 1 && (wake_revents & TTY_POLLIN));

    wake_count = 0;
    memset(&w, 0, sizeof w);
    w.events = TTY_POLLWINCH;
    w.wake = record_wake;
    CHECK("a WINCH waiter registers", tty_poll_register(&t, &w) == 0);
    ws.ws_row = 31;
    CHECK("resize ioctl succeeds again", tty_ioctl(&t, TIOCSWINSZ, &ws) == 0);
    CHECK("a resize wakes WINCH waiters",
          wake_count == 1 && (wake_revents & TTY_POLLWINCH));

    /* The 50 ms ESC deadline is visible to tty_poll. */
    setup(&t);
    raw_mode(&t);
    feed_str(&t, "\x1b");
    expect_no_key(&t, "the ESC is consumed into the pending sequence");
    CHECK("a pending ESC is not ready", tty_poll(&t, TTY_POLLIN, 0) == 0);
    fake_now = 50000000ull;
    CHECK("the ESC deadline makes it ready",
          (tty_poll(&t, TTY_POLLIN, 0) & TTY_POLLIN) != 0);
    expect_key(&t, "and key_read returns ESC", TTY_KEY_ESC);

    CHECK("register rejects NULL",
          tty_poll_register(&t, NULL) == -EINVAL);
    memset(&w, 0, sizeof w);
    CHECK("register rejects an empty event mask",
          tty_poll_register(&t, &w) == -EINVAL);
    CHECK("poll rejects NULL", tty_poll(NULL, TTY_POLLIN, 0) == -EINVAL);
    (void)k;
}

static void test_hangup(void)
{
    tty_t    t;
    tty_key_t k;

    printf("hangup:\n");
    setup(&t);
    raw_mode(&t);
    tty_hangup(&t);
    CHECK("key_read fails after hangup", tty_key_read(&t, &k) == -EIO);
    CHECK("poll reports the hangup",
          (tty_poll(&t, TTY_POLLIN, 0) & TTY_POLLHUP) != 0);
}

/* Run every group; any failed check fails the process. */
int main(void)
{
    test_byte_keys();
    test_sequences();
    test_split();
    test_escape_timeout();
    test_esc_and_unknown();
    test_canonical();
    test_winsize();
    test_poll();
    test_hangup();

    printf("\n%s\n",
           failures ? "FAILED" : "all key/winsize/poll checks passed");
    return failures ? 1 : 0;
}
