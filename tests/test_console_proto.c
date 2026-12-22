// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * tests/test_console_proto.c - pins the console control protocol (plan 00
 * T5).
 *
 * The protocol lives in libc/include/console.h and is spoken by libc (the
 * client) and consrv (the server).  This test compiles that header against
 * the in-tree headers and the real libtty, and checks:
 *
 *   - the ABI constants: protocol tag, operation numbers, struct termios
 *     and struct winsize sizes and field offsets;
 *   - request encoding and reply decoding;
 *   - the operation -> ioctl mapping both sides share;
 *   - a simulated server that applies each operation to a real tty
 *     instance, exactly like consrv's control handler.
 */
#include <console.h>
#include <errno.h>
#include <stddef.h>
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

/* Payload size per operation, mirroring consrv's control handler. */
static size_t op_payload_size(uint32_t op)
{
    switch (op)
    {
    case CONSOLE_OP_GETATTR:
    case CONSOLE_OP_SETATTR:
        return sizeof(struct termios);
    case CONSOLE_OP_GETWINSZ:
    case CONSOLE_OP_SETWINSZ:
        return sizeof(struct winsize);
    case CONSOLE_OP_GETPGRP:
    case CONSOLE_OP_SETPGRP:
        return sizeof(int);
    default:
        return 0;
    }
}

/* The server side of one request, mirroring consrv's control handler. */
static void server_apply(tty_t *t, mupix_ipc_msg_t *req, void *payload)
{
    const uint32_t op = (uint32_t)req->words[0];
    const unsigned cmd = console_op_request(op, (uint32_t)req->words[2]);
    const size_t want = op_payload_size(op);
    int rc;

    if (!cmd || !want)
        rc = -ENOTTY;
    else if (req->words[1] != want)
        rc = -EINVAL;
    else
        rc = tty_ioctl(t, cmd, payload);

    req->words[0] = (uint64_t)(int64_t)rc;
    req->words[1] = 0;
    req->cap_fd = -1;
}

static void test_abi_constants(void)
{
    printf("ABI constants:\n");
    CHECK(CONSOLE_CTL_PROTO == 0x434f4e53u, "protocol tag is CONS");
    CHECK(CONSOLE_OP_GETATTR == 1 && CONSOLE_OP_SETATTR == 2 &&
              CONSOLE_OP_GETWINSZ == 3 && CONSOLE_OP_SETWINSZ == 4 &&
              CONSOLE_OP_GETPGRP == 5 && CONSOLE_OP_SETPGRP == 6,
          "operation numbers are fixed");
    CHECK(sizeof(struct termios) == 60, "struct termios is 60 bytes");
    CHECK(__builtin_offsetof(struct termios, c_iflag) == 0, "c_iflag at 0");
    CHECK(__builtin_offsetof(struct termios, c_oflag) == 4, "c_oflag at 4");
    CHECK(__builtin_offsetof(struct termios, c_cflag) == 8, "c_cflag at 8");
    CHECK(__builtin_offsetof(struct termios, c_lflag) == 12, "c_lflag at 12");
    CHECK(__builtin_offsetof(struct termios, c_line) == 16, "c_line at 16");
    CHECK(__builtin_offsetof(struct termios, c_cc) == 17, "c_cc at 17");
    CHECK(__builtin_offsetof(struct termios, c_ispeed) == 52, "c_ispeed at 52");
    CHECK(__builtin_offsetof(struct termios, c_ospeed) == 56, "c_ospeed at 56");
    CHECK(sizeof(struct winsize) == 8, "struct winsize is 8 bytes");
    CHECK(CONSOLE_CTL_PAYLOAD_MAX == sizeof(struct termios),
          "payload max is one termios");
}

static void test_encoding(void)
{
    mupix_ipc_msg_t msg;

    printf("request/reply encoding:\n");
    console_ctl_request(&msg, CONSOLE_OP_SETATTR, sizeof(struct termios),
                        TCSAFLUSH, 7);
    CHECK(msg.size == sizeof(mupix_ipc_msg_t), "envelope size");
    CHECK(msg.version == IPC_V2_VERSION, "envelope version");
    CHECK(msg.proto == CONSOLE_CTL_PROTO, "envelope protocol tag");
    CHECK(msg.cap_fd == 7, "capability fd is carried");
    CHECK(msg.words[0] == CONSOLE_OP_SETATTR, "op word");
    CHECK(msg.words[1] == sizeof(struct termios), "length word");
    CHECK(msg.words[2] == TCSAFLUSH, "action word");
    CHECK(msg.words[3] == 0, "reserved word");

    CHECK(console_op_request(CONSOLE_OP_GETATTR, 0) == TCGETS,
          "GETATTR maps to TCGETS");
    CHECK(console_op_request(CONSOLE_OP_SETATTR, TCSANOW) == TCSETS,
          "SETATTR/TCSANOW maps to TCSETS");
    CHECK(console_op_request(CONSOLE_OP_SETATTR, TCSADRAIN) == TCSETSW,
          "SETATTR/TCSADRAIN maps to TCSETSW");
    CHECK(console_op_request(CONSOLE_OP_SETATTR, TCSAFLUSH) == TCSETSF,
          "SETATTR/TCSAFLUSH maps to TCSETSF");
    CHECK(console_op_request(CONSOLE_OP_GETWINSZ, 0) == TIOCGWINSZ,
          "GETWINSZ maps to TIOCGWINSZ");
    CHECK(console_op_request(CONSOLE_OP_SETWINSZ, 0) == TIOCSWINSZ,
          "SETWINSZ maps to TIOCSWINSZ");
    CHECK(console_op_request(CONSOLE_OP_GETPGRP, 0) == TIOCGPGRP,
          "GETPGRP maps to TIOCGPGRP");
    CHECK(console_op_request(CONSOLE_OP_SETPGRP, 0) == TIOCSPGRP,
          "SETPGRP maps to TIOCSPGRP");
    CHECK(console_op_request(0xdead, 0) == 0, "unknown op maps to 0");

    msg.words[0] = (uint64_t)(int64_t)-EINVAL;
    msg.words[1] = 60;
    CHECK(console_ctl_status(&msg) == -EINVAL, "reply status decodes");
    CHECK(console_ctl_reply_len(&msg) == 60, "reply length decodes");
}

static void test_server_roundtrip(void)
{
    tty_t t;
    mupix_ipc_msg_t req;
    struct termios tio;
    struct termios got;
    struct winsize ws;
    struct winsize got_ws;

    printf("server round-trip on a real tty:\n");
    CHECK(tty_init(&t, 24, 80) == 0, "tty init 24x80");

    memset(&tio, 0, sizeof tio);
    console_ctl_request(&req, CONSOLE_OP_GETATTR, sizeof tio, 0, -1);
    server_apply(&t, &req, &tio);
    CHECK(console_ctl_status(&req) == 0, "GETATTR succeeds");
    CHECK(tty_getattr(&t, &got) == 0 &&
              memcmp(&tio, &got, sizeof got) == 0,
          "GETATTR returns the tty attributes");

    tio.c_lflag &= ~ECHO;
    console_ctl_request(&req, CONSOLE_OP_SETATTR, sizeof tio, TCSADRAIN, -1);
    server_apply(&t, &req, &tio);
    CHECK(console_ctl_status(&req) == 0, "SETATTR succeeds");
    CHECK(tty_getattr(&t, &got) == 0 && !(got.c_lflag & ECHO),
          "SETATTR changed the tty attributes");

    console_ctl_request(&req, CONSOLE_OP_SETATTR, 4, TCSANOW, -1);
    server_apply(&t, &req, &tio);
    CHECK(console_ctl_status(&req) == -EINVAL,
          "short SETATTR payload is EINVAL");

    memset(&got_ws, 0, sizeof got_ws);
    console_ctl_request(&req, CONSOLE_OP_GETWINSZ, sizeof got_ws, 0, -1);
    server_apply(&t, &req, &got_ws);
    CHECK(console_ctl_status(&req) == 0 && got_ws.ws_row == 24 &&
              got_ws.ws_col == 80,
          "GETWINSZ returns the default window");

    ws.ws_row = 30;
    ws.ws_col = 100;
    ws.ws_xpixel = 800;
    ws.ws_ypixel = 600;
    console_ctl_request(&req, CONSOLE_OP_SETWINSZ, sizeof ws, 0, -1);
    server_apply(&t, &req, &ws);
    CHECK(console_ctl_status(&req) == 0, "SETWINSZ succeeds");
    console_ctl_request(&req, CONSOLE_OP_GETWINSZ, sizeof got_ws, 0, -1);
    server_apply(&t, &req, &got_ws);
    CHECK(got_ws.ws_row == 30 && got_ws.ws_col == 100 &&
              got_ws.ws_xpixel == 800 && got_ws.ws_ypixel == 600,
          "SETWINSZ round-trips through GETWINSZ");

    {
        /* The foreground group (S3).  Existence validation lives in
         * consrv (it needs the kernel's process list); here the tty
         * stores whatever the protocol hands it. */
        int pgrp = -1;

        CHECK(tty_set_foreground(&t, 42) == 0, "tty has a foreground group");
        console_ctl_request(&req, CONSOLE_OP_GETPGRP, sizeof pgrp, 0, -1);
        server_apply(&t, &req, &pgrp);
        CHECK(console_ctl_status(&req) == 0 && pgrp == 42,
              "GETPGRP returns the foreground group");

        pgrp = 43;
        console_ctl_request(&req, CONSOLE_OP_SETPGRP, sizeof pgrp, 0, -1);
        server_apply(&t, &req, &pgrp);
        CHECK(console_ctl_status(&req) == 0, "SETPGRP succeeds");
        console_ctl_request(&req, CONSOLE_OP_GETPGRP, sizeof pgrp, 0, -1);
        server_apply(&t, &req, &pgrp);
        CHECK(pgrp == 43, "SETPGRP round-trips through GETPGRP");

        pgrp = -1;
        console_ctl_request(&req, CONSOLE_OP_SETPGRP, sizeof pgrp, 0, -1);
        server_apply(&t, &req, &pgrp);
        CHECK(console_ctl_status(&req) == -EINVAL,
              "SETPGRP rejects a negative group");
    }

    console_ctl_request(&req, 0xdead, sizeof ws, 0, -1);
    server_apply(&t, &req, &ws);
    CHECK(console_ctl_status(&req) == -ENOTTY, "unknown op is ENOTTY");

    tty_destroy(&t);
}

int main(void)
{
    test_abi_constants();
    test_encoding();
    test_server_roundtrip();

    printf("test_console_proto: %s\n",
           failures == 0 ? "PASS" : "FAIL");
    return failures == 0 ? 0 : 1;
}
