// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * ipc-server.c - the server half of the IPC ping-pong example.
 *
 * The endpoint handle is the rendezvous: the server creates it, forks,
 * and both sides use the same value because fork duplicates the handle
 * into the child's table (the object is shared, the slots are not).
 *
 *   server: endpoint_create -> fork -> recv -> reply
 *   client: (child)                     -> call
 *
 * Link with ipc-client.c; the pair is one program so the endpoint can be
 * inherited instead of passed through a name service.
 */
#include <unistd.h>

/* Defined in ipc-client.c. */
int ipc_client(int ep);

int main(void)
{
    uintptr_t words[4];
    int cap = -1;
    int ep;
    int pid;
    int status = 0;
    int rc;

    ep = endpoint_create();
    if (ep < 0)
        return 1;

    pid = fork();
    if (pid < 0)
    {
        close(ep);
        return 1;
    }

    if (pid == 0)
    {
        /* Child: client.  Its copy of the handle refers to the same
         * endpoint object as the parent's. */
        rc = ipc_client(ep);
        close(ep);
        return rc;
    }

    /* Parent: server.  One request, then answer it. */
    rc = recv(ep, words, &cap);
    if (rc == 0)
    {
        rc = reply(words[0] + 1, words[1] + 1, words[2] + 1, words[3] + 1);
    }

    /* Reap the client and use its status if the exchange failed. */
    wait(&status);
    close(ep);

    if (rc < 0)
        return 1;
    return status;
}
