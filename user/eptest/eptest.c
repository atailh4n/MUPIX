// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/eptest/eptest.c - round trip through endpoint file descriptors.
 *
 * Creates an endpoint, forks an echo server on the same endpoint, then
 * talks to it with the ordinary descriptor calls:
 *
 *   write(ep, "ping", 4)   ->  one message { 4, 'ping' } to the server
 *   read(ep, buf, 4)       <-  the server's reply { 4, 'pong' }
 *   write(ep, "quit", 4)   ->  the server exits
 *
 * The server uses recv()/send() so the test covers both faces of the
 * same object.  Prints PASS or FAIL on fd 1.
 */
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#define MSG_LEN 4

static int msg_is(const uintptr_t msg[4], const char *s)
{
    return msg[0] == (uintptr_t)MSG_LEN &&
           memcmp(&msg[1], s, (size_t)MSG_LEN) == 0;
}

static void report(const char *s)
{
    write(1, s, (int)strlen(s));
}

/* Echo server: answers every non-quit message with "pong". */
static void serve(int ep)
{
    uintptr_t msg[4];
    uintptr_t reply[4] = { MSG_LEN, 0, 0, 0 };
    int cap = -1;

    memcpy(&reply[1], "pong", MSG_LEN);

    for (;;) {
        if (recv(ep, msg, &cap) < 0)
            break;
        if (cap >= 0)
            close(cap);
        if (msg_is(msg, "quit"))
            break;
        if (send(ep, reply[0], reply[1], reply[2], reply[3], -1) < 0)
            break;
    }
    close(ep);
    exit(0);
}

int main(void)
{
    char out[MSG_LEN];
    int ep;
    int pid;
    int st;
    int ok = 0;

    ep = endpoint_create();
    if (ep < 0) {
        report("eptest: FAIL (no endpoint)\n");
        return 1;
    }

    pid = fork();
    if (pid == 0)
        serve(ep);
    if (pid < 0) {
        report("eptest: FAIL (no fork)\n");
        return 1;
    }

    if (write(ep, "ping", MSG_LEN) == MSG_LEN &&
        read(ep, out, MSG_LEN) == MSG_LEN &&
        memcmp(out, "pong", MSG_LEN) == 0)
        ok = 1;

    /* Stop the server (it exits on quit) and reap it. */
    write(ep, "quit", MSG_LEN);
    wait(&st);
    close(ep);

    report(ok ? "eptest: PASS\n" : "eptest: FAIL\n");
    return ok ? 0 : 1;
}
