// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/consrv/consrv.c - the user-space console server.
 *
 * The shell creates endpoints, forks, and the child execs this program
 * with the server-side endpoint fds as arguments.  The shell then dup2()s
 * the other ends onto fds 0/1/2, so every program (shell included) talks
 * to the console through IPC without knowing it: write(1, ...) is an
 * endpoint send and read(0, ...) is an endpoint receive.
 *
 * The server keeps the REAL console on the descriptors it inherited
 * (0/1/2 from the shell before the dup2).  It never touches them with
 * endpoint operations.
 *
 * USAGE: consrv <output-endpoint-fd> <input-endpoint-fd>
 *
 * PROTOCOL (four machine words per message; word0 is always the payload
 * length, words1..3 the payload - see kernel/ipc.h):
 *
 *   WRITE  client -> server, on the OUTPUT endpoint
 *          word0 = byte count (1..3*sizeof(uintptr_t)), words1..3 = bytes.
 *          The server writes the payload to the real console (fd 1).
 *          A long write(2) arrives as several WRITE messages.
 *
 *   KEY    input child -> client, on the INPUT endpoint
 *          word0 = 1, word1 = the key byte.
 *          read(0, &c, 1) in a client receives it as one byte.
 *
 * PROCESSES
 *   consrv (parent)  receives WRITE chunks and prints them.
 *   input child      reads the real console (fd 0, blocking) and sends
 *                    one KEY message per key.
 *
 * WHY TWO ENDPOINTS
 *   The first version shared ONE endpoint for both directions, as
 *   sketched.  With synchronous rendezvous IPC that is racy by
 *   construction: the parent and the client are both receivers on the
 *   same endpoint, so a KEY can be delivered to the parent.  Forwarding
 *   it then blocks the parent in send while the client may be blocked
 *   sending its echo - a deadlock that showed up on the second key.
 *   Direction-separated endpoints remove the race completely and keep
 *   the single-client v1 simple; per-client reply endpoints are still
 *   the later step for multiplexing several clients.
 */
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>

/* Largest payload one message carries (mirrors IPC_MSG_PAYLOAD_MAX). */
#define CONS_PAYLOAD_MAX (3 * sizeof(uintptr_t))

/* Parse a small non-negative decimal argument. */
static int parse_fd(const char *s)
{
    int v = 0;

    if (!s || !*s)
        return -1;
    for (; *s; s++) {
        if (*s < '0' || *s > '9')
            return -1;
        v = v * 10 + (*s - '0');
    }
    return v;
}

/*
 * Input child: the real console is fd 0 here.  A failed read means the
 * console is gone for good; sleep instead of spinning.
 */
static void input_loop(int in_ep)
{
    for (;;) {
        char c;

        if (read(0, &c, 1) != 1) {
            sleep(1);
            continue;
        }
        if (send(in_ep, 1, (uintptr_t)(unsigned char)c, 0, 0, -1) < 0)
            sleep(1);
    }
}

int main(int argc, char **argv)
{
    int out_ep;
    int in_ep;
    int child;

    if (argc < 3) {
        write(2, "consrv: usage: consrv <out-fd> <in-fd>\n", 38);
        return 1;
    }
    out_ep = parse_fd(argv[1]);
    in_ep = parse_fd(argv[2]);
    if (out_ep < 0 || in_ep < 0) {
        write(2, "consrv: bad endpoint fd\n", 24);
        return 1;
    }

    /*
     * Name the output endpoint for clients: /services/console.  Programs
     * normally reach the console through 0/1/2, but the name makes this
     * server discoverable like the others (and a future client can open
     * the console itself instead of inheriting it).
     */
    if (object_publish(out_ep, "console") < 0)
        write(2, "consrv: cannot publish /services/console\n", 41);

    /*
     * fds 0/1/2 are the real console here; the endpoints are extra fds.
     * A closed console (fd 0) only costs input, so keep serving output.
     */
    child = fork();
    if (child == 0) {
        input_loop(in_ep);
        return 0;
    }
    if (child < 0)
        write(2, "consrv: cannot fork input child\n", 32);

    for (;;) {
        uintptr_t msg[4];
        int cap = -1;

        if (recv(out_ep, msg, &cap) < 0)
            continue; /* endpoint gone: nothing left to serve */
        if (cap >= 0)
            close(cap);

        if (msg[0] > (uintptr_t)CONS_PAYLOAD_MAX)
            continue; /* malformed WRITE: drop it */
        write(1, (const char *)&msg[1], (int)msg[0]);
    }

    return 0;
}
