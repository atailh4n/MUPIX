// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * Host test: libtty termios core (plan 00 T1).
 *
 * Compiles the real libs/libtty sources against the in-tree <termios.h>
 * and exercises the T1 contract: defaults (flags, c_cc, speed), supported
 * flag round-trip, EINVAL for unsupported bits with no state change,
 * TCSANOW/TCSADRAIN/TCSAFLUSH semantics (drain and input discard are
 * observed through the output sink and the input ring), speed storage and
 * the TCGETS/TCSETS ioctls.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <termios.h>
#include <tty.h>

/*
 * The tty is driven directly, with no fd carrier: output draining is
 * observed through a recording sink and input discard through the input
 * ring, so TCSADRAIN/TCSAFLUSH are checked against real state instead of
 * mocked termios calls.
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
static unsigned char captured[256];
static size_t        captured_len;
static size_t        capture_chunk; /* max bytes per call; 0 = all */
static int           capture_fail;

static void capture_reset(void)
{
    captured_len = 0;
    capture_chunk = 0;
    capture_fail = 0;
}

static int capture_write(void *ctx, const void *buf, size_t len)
{
    size_t take = len;

    (void)ctx;
    if (capture_fail)
        return -EIO;
    if (capture_chunk && take > capture_chunk)
        take = capture_chunk;
    if (captured_len + take > sizeof captured)
        take = sizeof captured - captured_len;
    memcpy(captured + captured_len, buf, take);
    captured_len += take;
    return (int)take;
}

static int termios_equal(const struct termios *a, const struct termios *b)
{
    return a->c_iflag == b->c_iflag && a->c_oflag == b->c_oflag &&
           a->c_cflag == b->c_cflag && a->c_lflag == b->c_lflag &&
           a->c_line == b->c_line &&
           memcmp(a->c_cc, b->c_cc, sizeof a->c_cc) == 0 &&
           a->c_ispeed == b->c_ispeed && a->c_ospeed == b->c_ospeed;
}

/* T3 supported sets, spelled out here so the test does not depend on the
 * library's own masks. */
#define ALL_IFLAG                                                             \
    (IGNBRK | BRKINT | IGNPAR | PARMRK | INPCK | ISTRIP | INLCR | IGNCR |      \
     ICRNL | IXON | IXANY | IXOFF | IMAXBEL)
#define ALL_OFLAG (OPOST | ONLCR | OCRNL | ONOCR | ONLRET)
#define ALL_CFLAG (CS8 | CSTOPB | CREAD | PARENB | PARODD | HUPCL | CLOCAL)
#define ALL_LFLAG                                                             \
    (ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHONL | ECHOCTL | ECHOKE |        \
     IEXTEN | NOFLSH | TOSTOP)

static void test_defaults(void)
{
    tty_t          t;
    struct termios tio;

    printf("defaults:\n");

    CHECK("tty_init accepts 24x80", tty_init(&t, 24, 80) == 0);
    CHECK("winsize is 24x80", t.ws.ws_row == 24 && t.ws.ws_col == 80);
    CHECK("no foreground group yet", t.fg_pgid == 0);
    CHECK("not hung up", t.hung_up == 0);

    CHECK("tty_init rejects NULL", tty_init(NULL, 24, 80) == -EINVAL);
    CHECK("tty_init rejects zero rows", tty_init(&t, 0, 80) == -EINVAL);
    CHECK("tty_init rejects zero cols", tty_init(&t, 24, 0) == -EINVAL);

    CHECK("tty_init again", tty_init(&t, 24, 80) == 0);
    CHECK("tty_getattr works", tty_getattr(&t, &tio) == 0);
    CHECK("tty_getattr rejects NULL tty", tty_getattr(NULL, &tio) == -EINVAL);
    CHECK("tty_getattr rejects NULL out", tty_getattr(&t, NULL) == -EINVAL);

    CHECK("default iflag is cooked",
          (tio.c_iflag & (ICRNL | IXON)) == (ICRNL | IXON));
    CHECK("default oflag maps NL",
          (tio.c_oflag & (OPOST | ONLCR)) == (OPOST | ONLCR));
    CHECK("default lflag is cooked",
          (tio.c_lflag & (ISIG | ICANON | ECHO)) == (ISIG | ICANON | ECHO));
    CHECK("default cflag is 8-bit", (tio.c_cflag & CSIZE) == CS8);
    CHECK("default cflag enables reads", (tio.c_cflag & CREAD) != 0);
    CHECK("default cflag carries no baud bits", (tio.c_cflag & CBAUD) == 0);
    CHECK("default speed is 38400",
          cfgetispeed(&tio) == B38400 && cfgetospeed(&tio) == B38400);
    CHECK("default line discipline is 0", tio.c_line == 0);

    CHECK("VINTR default is ^C", tio.c_cc[VINTR] == 0x03);
    CHECK("VQUIT default is ^\\", tio.c_cc[VQUIT] == 0x1c);
    CHECK("VERASE default is DEL", tio.c_cc[VERASE] == 0x7f);
    CHECK("VKILL default is ^U", tio.c_cc[VKILL] == 0x15);
    CHECK("VEOF default is ^D", tio.c_cc[VEOF] == 0x04);
    CHECK("VMIN default is 1", tio.c_cc[VMIN] == 1);
    CHECK("VTIME default is 0", tio.c_cc[VTIME] == 0);
    CHECK("VSTART/VSTOP default to ^Q/^S",
          tio.c_cc[VSTART] == 0x11 && tio.c_cc[VSTOP] == 0x13);
    CHECK("VSUSP default is ^Z", tio.c_cc[VSUSP] == 0x1a);
    CHECK("VWERASE/VREPRINT/VLNEXT defaults",
          tio.c_cc[VWERASE] == 0x17 && tio.c_cc[VREPRINT] == 0x12 &&
              tio.c_cc[VLNEXT] == 0x16);
    CHECK("VEOL/VEOL2 default to disabled",
          tio.c_cc[VEOL] == 0 && tio.c_cc[VEOL2] == 0);
}

static void test_roundtrip(void)
{
    tty_t          t;
    struct termios want;
    struct termios got;

    printf("flag round-trip:\n");

    tty_init(&t, 24, 80);
    tty_getattr(&t, &want);
    want.c_iflag = ALL_IFLAG;
    want.c_oflag = ALL_OFLAG;
    want.c_cflag = ALL_CFLAG;
    want.c_lflag = ALL_LFLAG;
    want.c_cc[VEOF] = 0x05;

    CHECK("all supported flags are accepted",
          tty_setattr(&t, &want, TCSANOW) == 0);
    CHECK("tty_getattr after set", tty_getattr(&t, &got) == 0);
    CHECK("iflag round-trips", got.c_iflag == want.c_iflag);
    CHECK("oflag round-trips", got.c_oflag == want.c_oflag);
    CHECK("cflag round-trips", got.c_cflag == want.c_cflag);
    CHECK("lflag round-trips", got.c_lflag == want.c_lflag);
    CHECK("c_cc round-trips",
          memcmp(got.c_cc, want.c_cc, sizeof want.c_cc) == 0);

    /* Raw mode: the canonical/echo bits go away. */
    want.c_lflag &= ~(ICANON | ECHO | ISIG);
    want.c_cc[VMIN] = 1;
    want.c_cc[VTIME] = 5;
    CHECK("raw mode is accepted", tty_setattr(&t, &want, TCSANOW) == 0);
    tty_getattr(&t, &got);
    CHECK("raw mode round-trips", termios_equal(&got, &want));
    CHECK("raw VMIN/VTIME are kept",
          got.c_cc[VMIN] == 1 && got.c_cc[VTIME] == 5);
}

static void expect_rejected(tty_t *t, const struct termios *bad,
                            const char *desc)
{
    struct termios before;
    struct termios after;

    tty_getattr(t, &before);
    CHECK(desc, tty_setattr(t, bad, TCSANOW) == -EINVAL);
    tty_getattr(t, &after);
    CHECK("  rejected attributes leave the state unchanged",
          termios_equal(&before, &after));
}

static void test_unsupported(void)
{
    tty_t          t;
    struct termios base;
    struct termios bad;

    printf("unsupported flags:\n");

    tty_init(&t, 24, 80);
    tty_getattr(&t, &base);

    bad = base;
    bad.c_iflag |= IUCLC;
    expect_rejected(&t, &bad, "iflag IUCLC is rejected");

    bad = base;
    bad.c_oflag |= OLCUC;
    expect_rejected(&t, &bad, "oflag OLCUC is rejected");

    bad = base;
    bad.c_lflag |= ECHOPRT;
    expect_rejected(&t, &bad, "lflag ECHOPRT is rejected");

    bad = base;
    bad.c_lflag |= PENDIN;
    expect_rejected(&t, &bad, "lflag PENDIN is rejected");

    bad = base;
    bad.c_lflag |= EXTPROC;
    expect_rejected(&t, &bad, "lflag EXTPROC is rejected");

    bad = base;
    bad.c_cflag = (bad.c_cflag & ~(tcflag_t)CSIZE) | CS7;
    expect_rejected(&t, &bad, "CS7 is rejected (only CS8)");

    bad = base;
    bad.c_cflag |= CRTSCTS;
    expect_rejected(&t, &bad, "cflag CRTSCTS is rejected");

    bad = base;
    bad.c_cflag |= B9600;
    expect_rejected(&t, &bad, "baud bits in c_cflag are rejected");

    bad = base;
    bad.c_line = 1;
    expect_rejected(&t, &bad, "unknown line discipline is rejected");

    CHECK("unknown tcsetattr action is rejected",
          tty_setattr(&t, &base, 99) == -EINVAL);
    CHECK("tty_setattr rejects NULL termios",
          tty_setattr(&t, NULL, TCSANOW) == -EINVAL);
}

static void test_drain(void)
{
    tty_t          t;
    struct termios tio;
    struct termios want;

    printf("TCSADRAIN:\n");

    tty_init(&t, 24, 80);
    capture_reset();
    tty_set_output(&t, capture_write, NULL);
    tty_getattr(&t, &tio);

    CHECK("tty_write accepts 5 bytes", tty_write(&t, "hello", 5) == 5);
    CHECK("nothing reaches the sink before a drain", captured_len == 0);

    CHECK("TCSANOW does not drain",
          tty_setattr(&t, &tio, TCSANOW) == 0 && captured_len == 0);

    capture_chunk = 2; /* exercise partial sink writes */
    CHECK("TCSADRAIN succeeds", tty_setattr(&t, &tio, TCSADRAIN) == 0);
    CHECK("TCSADRAIN handed every byte to the sink",
          captured_len == 5 && memcmp(captured, "hello", 5) == 0);

    capture_reset();
    capture_fail = 1;
    tty_write(&t, "x", 1);
    want = tio;
    want.c_lflag &= ~ECHO;
    CHECK("a sink error fails TCSADRAIN",
          tty_setattr(&t, &want, TCSADRAIN) == -EIO);
    {
        struct termios got;

        tty_getattr(&t, &got);
        CHECK("  failed TCSADRAIN applies nothing", termios_equal(&got, &tio));
    }

    capture_reset();
    tty_set_output(&t, NULL, NULL);
    CHECK("tty_write works with no sink", tty_write(&t, "abc", 3) == 3);
    CHECK("drain with no sink succeeds", tty_drain(&t) == 0);
    CHECK("nothing was captured without a sink", captured_len == 0);
}

static void test_flush(void)
{
    tty_t          t;
    struct termios tio;
    char           c;

    printf("TCSAFLUSH:\n");

    tty_init(&t, 24, 80);
    capture_reset();
    tty_set_output(&t, capture_write, NULL);
    tty_getattr(&t, &tio);
    /* Echo is T2's line discipline; keep the output check about "out". */
    tio.c_lflag &= ~ECHO;
    CHECK("echo off is accepted", tty_setattr(&t, &tio, TCSANOW) == 0);

    tty_input(&t, "abc", 3);
    tty_write(&t, "out", 3);
    CHECK("TCSAFLUSH succeeds", tty_setattr(&t, &tio, TCSAFLUSH) == 0);
    CHECK("TCSAFLUSH drained the output first",
          captured_len == 3 && memcmp(captured, "out", 3) == 0);
    CHECK("TCSAFLUSH discarded unread input", tty_read(&t, &c, 1) == -EAGAIN);

    tty_input(&t, "abc", 3);
    CHECK("TCSANOW succeeds", tty_setattr(&t, &tio, TCSANOW) == 0);
    CHECK("an incomplete line is not readable", tty_read(&t, &c, 1) == -EAGAIN);
    tty_input(&t, "\n", 1);
    CHECK("TCSANOW keeps the input",
          tty_read(&t, &c, 1) == 1 && c == 'a');

    CHECK("TCSAFLUSH clears the leftovers",
          tty_setattr(&t, &tio, TCSAFLUSH) == 0);
    tty_input(&t, "z\n", 2);
    CHECK("TCSADRAIN succeeds", tty_setattr(&t, &tio, TCSADRAIN) == 0);
    CHECK("TCSADRAIN keeps the input",
          tty_read(&t, &c, 1) == 1 && c == 'z');
}

static void test_speed(void)
{
    tty_t          t;
    struct termios tio;
    struct termios got;
    tcflag_t       cflag;

    printf("speed fields:\n");

    tty_init(&t, 24, 80);
    tty_getattr(&t, &tio);
    cflag = tio.c_cflag;

    CHECK("cfsetispeed succeeds", cfsetispeed(&tio, B115200) == 0);
    CHECK("cfsetispeed leaves c_cflag alone", tio.c_cflag == cflag);
    CHECK("cfsetospeed succeeds", cfsetospeed(&tio, B9600) == 0);
    CHECK("cfsetispeed rejects NULL", cfsetispeed(NULL, B9600) == -1);

    CHECK("speeds are accepted by tty_setattr",
          tty_setattr(&t, &tio, TCSANOW) == 0);
    tty_getattr(&t, &got);
    CHECK("input speed round-trips", cfgetispeed(&got) == B115200);
    CHECK("output speed round-trips", cfgetospeed(&got) == B9600);
}

static void test_ioctl_and_state(void)
{
    tty_t          t;
    struct termios tio;
    struct termios got;
    char           c;

    printf("ioctl and state:\n");

    tty_init(&t, 24, 80);
    CHECK("TCGETS returns the attributes", tty_ioctl(&t, TCGETS, &tio) == 0);

    tio.c_lflag &= ~ECHO;
    CHECK("TCSETS applies them", tty_ioctl(&t, TCSETS, &tio) == 0);
    CHECK("TCGETS reads them back", tty_ioctl(&t, TCGETS, &got) == 0);
    CHECK("TCSETS went through tty_setattr", (got.c_lflag & ECHO) == 0);

    CHECK("unknown ioctl is ENOTTY", tty_ioctl(&t, 0xdeadbeefu, &got) == -ENOTTY);
    CHECK("TCGETS needs an argument", tty_ioctl(&t, TCGETS, NULL) == -EINVAL);
    CHECK("tty_ioctl rejects NULL tty",
          tty_ioctl(NULL, TCGETS, &got) == -EINVAL);

    CHECK("tty_set_size works",
          tty_set_size(&t, 40, 100) == 0 && t.ws.ws_row == 40 &&
              t.ws.ws_col == 100);
    CHECK("tty_set_size rejects zero", tty_set_size(&t, 0, 80) == -EINVAL);

    CHECK("tty_set_foreground works",
          tty_set_foreground(&t, 42) == 0 && t.fg_pgid == 42);
    CHECK("tty_set_foreground rejects a negative pgid",
          tty_set_foreground(&t, -1) == -EINVAL);

    tty_hangup(&t);
    CHECK("hangup makes reads fail", tty_read(&t, &c, 1) == -EIO);
    CHECK("hangup makes writes fail", tty_write(&t, "x", 1) == -EIO);
}

/* Run every group; any failed check fails the process. */
int main(void)
{
    test_defaults();
    test_roundtrip();
    test_unsupported();
    test_drain();
    test_flush();
    test_speed();
    test_ioctl_and_state();

    printf("\n%s\n", failures ? "FAILED" : "all termios checks passed");
    return failures ? 1 : 0;
}
