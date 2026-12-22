// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * tests/test_console_ctl.c - the shared server side of the CONS protocol.
 *
 * libs/libconsole/src/ctl.c is linked by both consrv and dispsrv, so this
 * test pins the one implementation: payload sizes, foreground-group
 * validation, every operation applied to a real libtty instance and the
 * session defaults.
 */
#include <console.h>
#include <console_srv.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <tty.h>

static int failures;

#define CHECK(cond, name)                                                \
    do                                                                   \
    {                                                                    \
        if (cond)                                                        \
            printf("PASS %s\n", name);                                    \
        else                                                             \
        {                                                                \
            printf("FAIL %s\n", name);                                    \
            failures++;                                                  \
        }                                                                \
    } while (0)

static void test_sizes(void)
{
    printf("payload sizes:\n");
    CHECK(console_ctl_size(CONSOLE_OP_GETATTR) == sizeof(struct termios),
          "GETATTR is one termios");
    CHECK(console_ctl_size(CONSOLE_OP_SETATTR) == sizeof(struct termios),
          "SETATTR is one termios");
    CHECK(console_ctl_size(CONSOLE_OP_GETWINSZ) == sizeof(struct winsize),
          "GETWINSZ is one winsize");
    CHECK(console_ctl_size(CONSOLE_OP_SETWINSZ) == sizeof(struct winsize),
          "SETWINSZ is one winsize");
    CHECK(console_ctl_size(CONSOLE_OP_GETPGRP) == sizeof(int32_t),
          "GETPGRP is one int32");
    CHECK(console_ctl_size(CONSOLE_OP_SETPGRP) == sizeof(int32_t),
          "SETPGRP is one int32");
    CHECK(console_ctl_size(0xdead) == 0, "unknown op has no payload");
}

static void test_apply(void)
{
    tty_t t;
    struct termios tio;
    struct termios got;
    struct winsize ws;
    struct winsize got_ws;
    int32_t pgrp;

    printf("apply on a real tty:\n");
    CHECK(tty_init(&t, 24, 80) == 0, "tty init 24x80");

    memset(&tio, 0, sizeof tio);
    CHECK(console_ctl_apply(&t, CONSOLE_OP_GETATTR, 0, &tio, sizeof tio) == 0,
          "GETATTR succeeds");
    CHECK(tty_getattr(&t, &got) == 0 && memcmp(&tio, &got, sizeof got) == 0,
          "GETATTR returns the tty attributes");

    tio.c_lflag &= ~ECHO;
    CHECK(console_ctl_apply(&t, CONSOLE_OP_SETATTR, TCSADRAIN, &tio,
                            sizeof tio) == 0,
          "SETATTR succeeds");
    CHECK(tty_getattr(&t, &got) == 0 && !(got.c_lflag & ECHO),
          "SETATTR changed the tty attributes");

    CHECK(console_ctl_apply(&t, CONSOLE_OP_SETATTR, TCSANOW, &tio, 4) == -EINVAL,
          "short SETATTR payload is EINVAL");

    memset(&got_ws, 0, sizeof got_ws);
    CHECK(console_ctl_apply(&t, CONSOLE_OP_GETWINSZ, 0, &got_ws,
                            sizeof got_ws) == 0 &&
              got_ws.ws_row == 24 && got_ws.ws_col == 80,
          "GETWINSZ returns the default window");

    ws.ws_row = 30;
    ws.ws_col = 100;
    ws.ws_xpixel = 800;
    ws.ws_ypixel = 600;
    CHECK(console_ctl_apply(&t, CONSOLE_OP_SETWINSZ, 0, &ws, sizeof ws) == 0,
          "SETWINSZ succeeds");
    CHECK(console_ctl_apply(&t, CONSOLE_OP_GETWINSZ, 0, &got_ws,
                            sizeof got_ws) == 0 &&
              got_ws.ws_row == 30 && got_ws.ws_col == 100 &&
              got_ws.ws_xpixel == 800 && got_ws.ws_ypixel == 600,
          "SETWINSZ round-trips through GETWINSZ");

    CHECK(console_ctl_apply(&t, CONSOLE_OP_SETPGRP, 0, &(int32_t){ 1 },
                            sizeof(int32_t)) == 0,
          "SETPGRP accepts PID 1's group");
    CHECK(console_ctl_apply(&t, CONSOLE_OP_GETPGRP, 0, &pgrp, sizeof pgrp) == 0 &&
              pgrp == 1,
          "GETPGRP returns the foreground group");
    pgrp = 0;
    CHECK(console_ctl_apply(&t, CONSOLE_OP_SETPGRP, 0, &pgrp, sizeof pgrp) ==
              -EINVAL,
          "SETPGRP rejects a non-positive group");
    pgrp = 2;
    CHECK(console_ctl_apply(&t, CONSOLE_OP_SETPGRP, 0, &pgrp, sizeof pgrp) ==
              -EPERM,
          "SETPGRP rejects an unknown group");

    CHECK(console_ctl_apply(&t, 0xdead, 0, &ws, sizeof ws) == -ENOTTY,
          "unknown op is ENOTTY");
    CHECK(console_ctl_apply(&t, CONSOLE_OP_GETATTR, 0, NULL, sizeof tio) ==
              -EINVAL,
          "missing payload is EINVAL");

    tty_destroy(&t);
}

static void test_defaults(void)
{
    tty_t t;
    struct termios tio;

    printf("session defaults:\n");
    if (tty_init(&t, 24, 80) < 0)
    {
        CHECK(0, "tty init");
        return;
    }
    console_tty_defaults(&t);
    CHECK(tty_getattr(&t, &tio) == 0, "attributes readable");
    CHECK(!(tio.c_lflag & (ICANON | ECHO | ISIG | IEXTEN)),
          "canonical, echo, signals and extensions are off");
    CHECK((tio.c_oflag & (OPOST | ONLCR)) == (OPOST | ONLCR),
          "output post-processing keeps ONLCR");
    CHECK(tio.c_cc[VMIN] == 1 && tio.c_cc[VTIME] == 0, "VMIN=1 VTIME=0");
    tty_destroy(&t);
}

int main(void)
{
    test_sizes();
    test_apply();
    test_defaults();

    printf("test_console_ctl: %s\n", failures == 0 ? "PASS" : "FAIL");
    return failures == 0 ? 0 : 1;
}
