// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * Host test: libtty line discipline (plan 00 T2).
 *
 * Compiles the real libs/libtty sources against the in-tree headers and
 * drives the input path byte by byte: iflag translation, IXON/IXOFF,
 * ISIG through the signal hook, canonical editing (EOF/erase/kill/werase/
 * reprint/lnext/VEOL), ECHO*, raw VMIN/VTIME with a fake clock, overflow
 * accounting and TCSAFLUSH.
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

#include <termios.h>
#include <tty.h>

/*
 * The tty is driven directly, with no fd carrier: input goes through
 * tty_input(), output is observed through a recording sink and the signal
 * hook records what ISIG asked for.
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

/* Signal hook that records what the line discipline asks for. */
static int recorded[16];
static int recorded_count;

static void record_signal(void *ctx, int sig)
{
    (void)ctx;
    if (recorded_count < 16)
        recorded[recorded_count] = sig;
    recorded_count++;
}

/* Deterministic clock for VTIME. */
static uint64_t fake_now;

static uint64_t fake_clock(void *ctx)
{
    (void)ctx;
    return fake_now;
}

static void setup(tty_t *t)
{
    struct termios tio;

    tty_init(t, 24, 80);
    captured_len = 0;
    recorded_count = 0;
    fake_now = 0;
    tty_set_output(t, capture_write, NULL);
    tty_set_clock(t, fake_clock, NULL);
    tty_set_signal(t, record_signal, NULL);
    /* Output post-processing (OPOST/ONLCR/...) belongs to the T3 output
     * path and is covered by test_vt100; this suite asserts the
     * discipline's echo bytes verbatim. */
    tty_getattr(t, &tio);
    tio.c_oflag = 0;
    tty_setattr(t, &tio, TCSANOW);
}

static void feed(tty_t *t, const void *buf, size_t n)
{
    tty_input(t, buf, n);
}

static void feed_str(tty_t *t, const char *s)
{
    feed(t, s, strlen(s));
}

/* Drain and compare the echoed output; resets the capture afterwards. */
static void expect_output(tty_t *t, const char *desc, const void *want,
                          size_t n)
{
    tty_drain(t);
    CHECK(desc,
          captured_len == n && (n == 0 || memcmp(captured, want, n) == 0));
    captured_len = 0;
}

/* Read with plenty of room and compare. */
static void expect_read(tty_t *t, const char *desc, const void *want, size_t n)
{
    unsigned char got[MAX_CANON + 16];
    int           r = tty_read(t, got, sizeof got);

    CHECK(desc, r == (int)n && (n == 0 || memcmp(got, want, n) == 0));
}

static void expect_no_read(tty_t *t, const char *desc)
{
    unsigned char got[8];

    CHECK(desc, tty_read(t, got, sizeof got) == -EAGAIN);
}

/* Set raw mode (no ICANON/ECHO/ISIG) with the given VMIN/VTIME. */
static void raw_mode(tty_t *t, unsigned char vmin, unsigned char vtime)
{
    struct termios tio;

    tty_getattr(t, &tio);
    tio.c_lflag &= ~(ICANON | ECHO | ISIG);
    tio.c_cc[VMIN] = vmin;
    tio.c_cc[VTIME] = vtime;
    (void)tty_setattr(t, &tio, TCSANOW);
}

static void test_canonical_basic(void)
{
    tty_t t;

    printf("canonical basics:\n");

    setup(&t);
    feed_str(&t, "hello\n");
    expect_read(&t, "a complete line is readable", "hello\n", 6);
    expect_no_read(&t, "the line is consumed");
    expect_output(&t, "the line is echoed", "hello\n", 6);

    setup(&t);
    feed_str(&t, "abc");
    expect_no_read(&t, "an incomplete line is not readable");
    feed_str(&t, "\n");
    expect_read(&t, "newline completes it", "abc\n", 4);

    setup(&t);
    feed_str(&t, "a\nb\n");
    expect_read(&t, "one line per read", "a\n", 2);
    expect_read(&t, "the second line follows", "b\n", 2);

    setup(&t);
    feed_str(&t, "abc\n");
    {
        char c;
        CHECK("a short read takes a prefix",
              tty_read(&t, &c, 1) == 1 && c == 'a');
        expect_read(&t, "the rest of the line remains", "bc\n", 3);
    }

    setup(&t);
    {
        struct termios tio;

        tty_getattr(&t, &tio);
        tio.c_cc[VMIN] = 5;
        tio.c_cc[VTIME] = 5;
        (void)tty_setattr(&t, &tio, TCSANOW);
    }
    feed_str(&t, "ab\n");
    expect_read(&t, "canonical mode ignores VMIN/VTIME", "ab\n", 3);
}

static void test_eof(void)
{
    tty_t t;

    printf("VEOF:\n");

    setup(&t);
    feed_str(&t, "\x04");
    expect_read(&t, "VEOF on an empty line returns 0", "", 0);
    expect_no_read(&t, "the EOF marker is consumed");
    expect_output(&t, "VEOF is not echoed", "", 0);

    setup(&t);
    feed_str(&t, "abc\x04");
    expect_read(&t, "VEOF completes a non-empty line", "abc", 3);

    setup(&t);
    feed_str(&t, "x\n\x04y\n");
    expect_read(&t, "a queued line comes before the EOF", "x\n", 2);
    expect_read(&t, "then the EOF marker", "", 0);
    expect_read(&t, "then the later line", "y\n", 2);
}

static void test_erase_kill(void)
{
    tty_t t;

    printf("VERASE/VKILL:\n");

    setup(&t);
    feed_str(&t, "abx\x7f\n");
    expect_read(&t, "VERASE removes the last character", "ab\n", 3);
    expect_output(&t, "VERASE echoes backspace-space-backspace",
                  "abx\b \b\n", 7);

    setup(&t);
    feed_str(&t, "abc\x15" "d\n");
    expect_read(&t, "VKILL clears the line", "d\n", 2);
    /* ECHOKE+ECHOE (defaults): each killed char is erased in place. */
    expect_output(&t, "VKILL with ECHOKE erases the line",
                  "abc\b \b\b \b\b \bd\n", 14);

    setup(&t);
    {
        struct termios tio;

        tty_getattr(&t, &tio);
        tio.c_lflag &= ~ECHOKE; /* ECHOK remains */
        (void)tty_setattr(&t, &tio, TCSANOW);
    }
    feed_str(&t, "abc\x15" "d\n");
    expect_read(&t, "VKILL without ECHOKE still clears", "d\n", 2);
    expect_output(&t, "VKILL with ECHOK echoes a newline", "abc\nd\n", 6);

    setup(&t);
    {
        struct termios tio;

        tty_getattr(&t, &tio);
        tio.c_lflag &= ~ECHOE;
        (void)tty_setattr(&t, &tio, TCSANOW);
    }
    feed_str(&t, "ab\x7f\n");
    expect_read(&t, "VERASE works without ECHOE", "a\n", 2);
    expect_output(&t, "VERASE without ECHOE echoes nothing",
                  "ab\n", 3);

    setup(&t);
    feed_str(&t, "\x7f\x7f\n");
    expect_read(&t, "VERASE on an empty line is a no-op", "\n", 1);
}

static void test_werase_reprint(void)
{
    tty_t t;

    printf("VWERASE/VREPRINT:\n");

    setup(&t);
    feed_str(&t, "foo bar\x17\n");
    expect_read(&t, "VWERASE removes the last word", "foo \n", 5);
    expect_output(&t, "VWERASE erases the word",
                  "foo bar\b \b\b \b\b \b\n", 17);

    setup(&t);
    feed_str(&t, "  words  \x17\n");
    expect_read(&t, "VWERASE skips trailing blanks", "  \n", 3);

    setup(&t);
    feed_str(&t, "ab\x12\n");
    expect_read(&t, "VREPRINT leaves the line intact", "ab\n", 3);
    expect_output(&t, "VREPRINT echoes a newline and the line",
                  "ab\nab\n", 6);

    setup(&t);
    {
        struct termios tio;

        tty_getattr(&t, &tio);
        tio.c_lflag &= ~IEXTEN;
        (void)tty_setattr(&t, &tio, TCSANOW);
    }
    feed_str(&t, "ab\x17\x12\n");
    expect_read(&t, "without IEXTEN, VWERASE/VREPRINT are data",
                "ab\x17\x12\n", 5);
}

static void test_lnext(void)
{
    tty_t t;

    printf("VLNEXT:\n");

    setup(&t);
    feed_str(&t, "a\x16\x04" "b\n");
    expect_read(&t, "VLNEXT makes the next byte literal", "a\x04" "b\n", 4);
    expect_output(&t, "VLNEXT echoes both characters",
                  "a^V^Db\n", 7);

    setup(&t);
    feed_str(&t, "\x16\x7f\n");
    expect_read(&t, "VLNEXT quotes VERASE", "\x7f\n", 2);
}

static void test_veol(void)
{
    tty_t t;
    struct termios tio;

    printf("VEOL/VEOL2:\n");

    setup(&t);
    tty_getattr(&t, &tio);
    tio.c_cc[VEOL] = ';';
    tio.c_cc[VEOL2] = ':';
    (void)tty_setattr(&t, &tio, TCSANOW);

    feed_str(&t, "abc;");
    expect_read(&t, "VEOL terminates a line", "abc;", 4);
    feed_str(&t, "de:");
    expect_read(&t, "VEOL2 terminates a line", "de:", 3);
    feed_str(&t, "f");
    expect_no_read(&t, "a disabled delimiter is not a terminator");
    feed_str(&t, "\n");
    expect_read(&t, "newline still terminates", "f\n", 2);
}

static void test_iflag(void)
{
    tty_t          t;
    struct termios tio;
    unsigned char  c;

    printf("input flags:\n");

    setup(&t);
    feed_str(&t, "x\r");
    expect_read(&t, "ICRNL maps CR to NL", "x\n", 2);

    setup(&t);
    tty_getattr(&t, &tio);
    tio.c_iflag &= ~ICRNL;
    tio.c_iflag |= INLCR;
    (void)tty_setattr(&t, &tio, TCSANOW);
    feed_str(&t, "a\n\x04");
    expect_read(&t, "INLCR maps NL to CR (not a terminator)", "a\r", 2);

    setup(&t);
    tty_getattr(&t, &tio);
    tio.c_iflag |= IGNCR;
    (void)tty_setattr(&t, &tio, TCSANOW);
    feed_str(&t, "a\rb\n");
    expect_read(&t, "IGNCR drops CR", "ab\n", 3);

    setup(&t);
    tty_getattr(&t, &tio);
    tio.c_iflag |= ISTRIP;
    (void)tty_setattr(&t, &tio, TCSANOW);
    c = 0xC1;
    feed(&t, &c, 1);
    feed_str(&t, "\n");
    expect_read(&t, "ISTRIP clears the eighth bit", "A\n", 2);
}

static void test_echo(void)
{
    tty_t          t;
    struct termios tio;
    unsigned char  ctl = 0x01;

    printf("ECHO family:\n");

    setup(&t);
    tty_getattr(&t, &tio);
    tio.c_lflag &= ~ECHO;
    (void)tty_setattr(&t, &tio, TCSANOW);
    feed_str(&t, "hi\n");
    expect_output(&t, "ECHO off echoes nothing", "", 0);

    setup(&t);
    tty_getattr(&t, &tio);
    tio.c_lflag &= ~ECHO;
    tio.c_lflag |= ECHONL;
    (void)tty_setattr(&t, &tio, TCSANOW);
    feed_str(&t, "hi\n");
    expect_output(&t, "ECHONL echoes only the newline", "\n", 1);

    setup(&t);
    feed(&t, &ctl, 1);
    expect_output(&t, "ECHOCTL shows control characters as ^X", "^A", 2);

    setup(&t);
    tty_getattr(&t, &tio);
    tio.c_lflag &= ~ECHOCTL;
    (void)tty_setattr(&t, &tio, TCSANOW);
    feed(&t, &ctl, 1);
    expect_output(&t, "without ECHOCTL the byte is echoed raw", &ctl, 1);

    setup(&t);
    feed_str(&t, "a\x01\x7f");
    expect_output(&t, "erasing a control character erases two columns",
                  "a^A\b \b\b \b", 9);
}

static void test_isig(void)
{
    tty_t          t;
    struct termios tio;

    printf("ISIG:\n");

    setup(&t);
    feed_str(&t, "ab\x03" "cd\n");
    CHECK("VINTR records SIGINT", recorded_count == 1 && recorded[0] == SIGINT);
    expect_read(&t, "ISIG flushes the edit line", "cd\n", 3);
    expect_output(&t, "VINTR echoes ^C", "ab^Ccd\n", 7);

    setup(&t);
    tty_getattr(&t, &tio);
    tio.c_lflag |= NOFLSH;
    (void)tty_setattr(&t, &tio, TCSANOW);
    feed_str(&t, "xy\x03z\n");
    CHECK("VINTR still records SIGINT", recorded_count == 1);
    expect_read(&t, "NOFLSH keeps the edit line", "xyz\n", 4);

    setup(&t);
    feed_str(&t, "\x1c\x1a");
    CHECK("VQUIT records SIGQUIT",
          recorded_count == 2 && recorded[0] == SIGQUIT);
    CHECK("VSUSP records SIGTSTP",
          recorded_count == 2 && recorded[1] == SIGTSTP);

    setup(&t);
    tty_getattr(&t, &tio);
    tio.c_lflag &= ~ISIG;
    (void)tty_setattr(&t, &tio, TCSANOW);
    feed_str(&t, "\x03\n");
    CHECK("without ISIG no signal is recorded", recorded_count == 0);
    expect_read(&t, "without ISIG VINTR is data", "\x03\n", 2);
}

static void test_ixon(void)
{
    tty_t          t;
    struct termios tio;

    printf("IXON:\n");

    setup(&t);
    feed_str(&t, "a");
    expect_output(&t, "echo before stop", "a", 1);
    feed_str(&t, "\x13" "b");
    expect_output(&t, "VSTOP holds output", "", 0);
    feed_str(&t, "\x11");
    expect_output(&t, "VSTART resumes output", "b", 1);
    feed_str(&t, "\n");
    expect_read(&t, "flow characters are not data", "ab\n", 3);

    setup(&t);
    tty_getattr(&t, &tio);
    tio.c_iflag |= IXANY;
    (void)tty_setattr(&t, &tio, TCSANOW);
    feed_str(&t, "a\x13");
    feed_str(&t, "b");
    expect_output(&t, "IXANY resumes on any character", "ab", 2);

    setup(&t);
    tty_getattr(&t, &tio);
    tio.c_iflag &= ~IXON;
    (void)tty_setattr(&t, &tio, TCSANOW);
    feed_str(&t, "a\x13" "b\x11" "\n");
    expect_read(&t, "without IXON, VSTOP/VSTART are data",
                "a\x13" "b\x11" "\n", 5);
}

static void test_ixoff(void)
{
    tty_t          t;
    struct termios tio;
    static unsigned char bulk[TTY_INQ_SIZE];
    static unsigned char sink[TTY_INQ_SIZE];
    size_t               i;
    size_t               high = TTY_INQ_SIZE * 3 / 4;
    size_t               low = TTY_INQ_SIZE / 4;

    printf("IXOFF:\n");

    setup(&t);
    tty_getattr(&t, &tio);
    tio.c_lflag &= ~(ICANON | ECHO);
    tio.c_iflag |= IXOFF;
    tio.c_cc[VMIN] = 0;
    (void)tty_setattr(&t, &tio, TCSANOW);

    for (i = 0; i < sizeof bulk; i++)
        bulk[i] = (unsigned char)('a' + i % 26);

    feed(&t, bulk, high);
    tty_drain(&t);
    CHECK("IXOFF sends VSTOP at the high watermark",
          captured_len == 1 && captured[0] == tio.c_cc[VSTOP]);
    captured_len = 0;

    CHECK("reading drains the queue",
          tty_read(&t, sink, high - low) == (int)(high - low));
    tty_drain(&t);
    CHECK("IXOFF sends VSTART at the low watermark",
          captured_len == 1 && captured[0] == tio.c_cc[VSTART]);
}

static void test_overflow(void)
{
    tty_t          t;
    struct termios tio;
    static unsigned char seq[TTY_INQ_SIZE + 8];
    static unsigned char line[MAX_CANON + 5];
    unsigned char        c;
    size_t               i;

    printf("overflow:\n");

    setup(&t);
    tty_getattr(&t, &tio);
    tio.c_iflag = 0; /* no flow control or CR/NL translation for the byte
                     * sequence below */
    tio.c_lflag &= ~(ICANON | ECHO | ISIG);
    tio.c_cc[VMIN] = 0;
    (void)tty_setattr(&t, &tio, TCSANOW);

    for (i = 0; i < sizeof seq; i++)
        seq[i] = (unsigned char)i;
    feed(&t, seq, sizeof seq);
    CHECK("the raw queue keeps its capacity", t.inq_len == TTY_INQ_SIZE);
    CHECK("dropped bytes are counted", t.inq_overflow == 8);
    CHECK("the oldest bytes were dropped",
          tty_read(&t, &c, 1) == 1 && c == 8);

    setup(&t);
    tty_getattr(&t, &tio);
    tio.c_lflag &= ~ECHO;
    (void)tty_setattr(&t, &tio, TCSANOW);
    memset(line, 'x', sizeof line);
    feed(&t, line, sizeof line);
    CHECK("the canonical buffer is capped", t.canon_len == MAX_CANON);
    CHECK("excess line bytes are counted", t.inq_overflow == 5);
    feed_str(&t, "\n");
    {
        static unsigned char got[MAX_CANON];

        CHECK("the truncated line is still committed",
              tty_read(&t, got, sizeof got) == MAX_CANON);
    }

    /* Whole canonical lines are dropped, never truncated, by a full
     * read queue. */
    setup(&t);
    tty_getattr(&t, &tio);
    tio.c_lflag &= ~ECHO;
    (void)tty_setattr(&t, &tio, TCSANOW);
    {
        static char big_line[MAX_CANON];

        memset(big_line, 'y', sizeof big_line - 1);
        big_line[sizeof big_line - 1] = '\n';
        feed(&t, big_line, sizeof big_line);
    }
    feed_str(&t, "second\n");
    CHECK("the oldest completed line is dropped", t.inq_overflow >= MAX_CANON);
    expect_read(&t, "the newer line survives", "second\n", 7);
}

static void test_vmin_vtime(void)
{
    tty_t         t;
    unsigned char got[16];

    printf("VMIN/VTIME:\n");

    setup(&t);
    raw_mode(&t, 1, 0);
    CHECK("VMIN=1 waits on an empty queue", tty_read(&t, got, 4) == -EAGAIN);
    feed_str(&t, "ab");
    CHECK("VMIN=1 returns what is there",
          tty_read(&t, got, 4) == 2 && got[0] == 'a' && got[1] == 'b');

    setup(&t);
    raw_mode(&t, 3, 0);
    feed_str(&t, "ab");
    CHECK("VMIN=3 waits for three bytes", tty_read(&t, got, 4) == -EAGAIN);
    feed_str(&t, "c");
    CHECK("VMIN=3 returns at three", tty_read(&t, got, 4) == 3);

    setup(&t);
    raw_mode(&t, 0, 0);
    CHECK("VMIN=0 VTIME=0 polls an empty queue as 0",
          tty_read(&t, got, 4) == 0);
    feed_str(&t, "ab");
    CHECK("VMIN=0 VTIME=0 returns what is available",
          tty_read(&t, got, 4) == 2);

    setup(&t);
    raw_mode(&t, 0, 2); /* 200 ms */
    CHECK("a TIME-only read starts the timer", tty_read(&t, got, 4) == -EAGAIN);
    fake_now = 199ull * 1000000ull;
    CHECK("the timeout has not expired yet", tty_read(&t, got, 4) == -EAGAIN);
    fake_now = 200ull * 1000000ull;
    CHECK("the timeout returns 0", tty_read(&t, got, 4) == 0);
    CHECK("the timer restarts", tty_read(&t, got, 4) == -EAGAIN);

    setup(&t);
    raw_mode(&t, 2, 1); /* 100 ms inter-byte */
    feed_str(&t, "a");
    fake_now = 1000ull * 1000000ull;
    CHECK("the inter-byte timer starts", tty_read(&t, got, 4) == -EAGAIN);
    fake_now += 50ull * 1000000ull;
    CHECK("before the inter-byte timeout", tty_read(&t, got, 4) == -EAGAIN);
    fake_now += 60ull * 1000000ull;
    CHECK("the inter-byte timeout returns the partial data",
          tty_read(&t, got, 4) == 1 && got[0] == 'a');

    setup(&t);
    raw_mode(&t, 5, 5);
    tty_set_nonblock(&t, 1);
    CHECK("a non-blocking empty read is EAGAIN",
          tty_read(&t, got, 4) == -EAGAIN);
    feed_str(&t, "ab");
    CHECK("a non-blocking read ignores VMIN", tty_read(&t, got, 4) == 2);
    tty_set_nonblock(&t, 0);
}

static void test_flush_and_switch(void)
{
    tty_t          t;
    struct termios tio;
    char           c;

    printf("flush and mode switch:\n");

    setup(&t);
    feed_str(&t, "abc\n");
    tty_getattr(&t, &tio);
    CHECK("TCSAFLUSH discards queued lines",
          tty_setattr(&t, &tio, TCSAFLUSH) == 0 &&
              tty_read(&t, &c, 1) == -EAGAIN);

    setup(&t);
    feed_str(&t, "abc");
    tty_getattr(&t, &tio);
    tio.c_lflag &= ~ICANON;
    CHECK("switching to raw succeeds",
          tty_setattr(&t, &tio, TCSANOW) == 0);
    CHECK("switching modes discards the half-edited line",
          tty_read(&t, &c, 1) == -EAGAIN);

    feed_str(&t, "xy");
    CHECK("raw bytes are readable immediately",
          tty_read(&t, &c, 1) == 1 && c == 'x');

    /* POSIX: only TCSAFLUSH discards unread input.  A completed canonical
     * line queued before an ICANON switch is still readable afterwards. */
    setup(&t);
    feed_str(&t, "keep\n");
    tty_getattr(&t, &tio);
    tio.c_lflag &= ~ICANON;
    CHECK("switching to raw succeeds", tty_setattr(&t, &tio, TCSANOW) == 0);
    CHECK("queued input survives an ICANON switch",
          tty_read(&t, &c, 1) == 1 && c == 'k');

    setup(&t);
    feed_str(&t, "drop\n");
    tty_getattr(&t, &tio);
    tio.c_lflag &= ~ICANON;
    CHECK("TCSAFLUSH switch succeeds", tty_setattr(&t, &tio, TCSAFLUSH) == 0);
    CHECK("TCSAFLUSH still discards queued input",
          tty_read(&t, &c, 1) == -EAGAIN);
}

/* Run every group; any failed check fails the process. */
int main(void)
{
    test_canonical_basic();
    test_eof();
    test_erase_kill();
    test_werase_reprint();
    test_lnext();
    test_veol();
    test_iflag();
    test_echo();
    test_isig();
    test_ixon();
    test_ixoff();
    test_overflow();
    test_vmin_vtime();
    test_flush_and_switch();

    printf("\n%s\n", failures ? "FAILED" : "all line discipline checks passed");
    return failures ? 1 : 0;
}
