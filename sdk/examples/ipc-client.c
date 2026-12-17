// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * ipc-client.c - the client half of the IPC ping-pong example.
 *
 * The endpoint descriptor is inherited: the server creates the endpoint,
 * forks, and the child (this code) calls through the same handle value.
 * fork duplicates handles into the child's table while both tables refer
 * to the same endpoint object (see sdk/ABI.md, "Handles").
 *
 * call() delivers four machine words and blocks until the server replies.
 */
#include <unistd.h>

int ipc_client(int ep)
{
    uintptr_t reply_words[4];
    int rc;

    rc = call(ep, 0x1111u, 0x2222u, 0x3333u, 0x4444u, reply_words);
    if (rc < 0)
        return 1;

    /* The server answers each word incremented by one. */
    if (reply_words[0] != 0x1112u || reply_words[1] != 0x2223u ||
        reply_words[2] != 0x3334u || reply_words[3] != 0x4445u)
        return 1;

    return 0;
}
