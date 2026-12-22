// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <errno.h>
#include <ipc.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/*
 * user/ipccredtest/ipccredtest.c - IPC peer credential snapshot (Auth-A A9).
 *
 * The client sends a message and then changes its own identity.  The
 * server must still see the credential captured at send time, and
 * security_check() over that snapshot must authorize a file the sender
 * owned while the current (post-setuid) identity would be denied.
 */

static int failures;

#define CHECK(cond, msg)                                                      \
    do                                                                        \
    {                                                                         \
        if (cond)                                                             \
            printf("  PASS: %s\n", msg);                                       \
        else                                                                  \
        {                                                                     \
            printf("  FAIL: %s\n", msg);                                       \
            failures++;                                                       \
        }                                                                     \
    } while (0)

static int run_child(int (*fn)(void))
{
    const int pid = fork();
    int status = 0;

    if (pid == 0)
        exit(fn());
    if (pid < 0)
        return -1;
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : 1;
}

/* A message without a preceding receive has no peer snapshot. */
static int case_no_message(void)
{
    mupix_ipc_msg_t msg;
    cred_info_t info;

    ipc_msg_init(&msg, 0x1234);
    CHECK(ipc_peer_cred(&msg, &info) < 0 && errno == ENOENT,
          "no received message -> ENOENT");
    return failures ? 1 : 0;
}

static int case_snapshot_wins(void)
{
    int ep = endpoint_create();
    int go[2];
    int result[2];
    int pid;
    int status = 0;
    char ok = 0;

    if (ep < 0 || pipe2(go, 0) < 0 || pipe2(result, 0) < 0)
        return 1;
    pid = fork();
    if (pid == 0)
    {
        mupix_ipc_msg_t msg;
        cred_info_t info, before;
        cred_t peer;
        object_security_t sec;
        char c = 0;

        close(go[1]);
        close(result[0]);
        if (getcred(&before) < 0)
            exit(1);

        ipc_msg_init(&msg, 0x1234);
        msg.flags = IPC_FLAG_PEER;
        if (ipc_recv_v2(ep, &msg) < 0)
            exit(1);

        /* The client changed identity after sending: wait for it. */
        (void)read(go[0], &c, 1);

        if (ipc_peer_cred(&msg, &info) < 0)
            exit(2);

        /* The snapshot is the sender as it was at send time. */
        if (info.uid != before.uid || info.euid != before.euid ||
            info.gid != before.gid || info.egid != before.egid)
            exit(3);

        /*
         * Server-side authorization: a 0600 file owned by the snapshot
         * identity is readable, while the sender's NEW identity is not.
         */
        object_security_init(&sec, before.euid, before.egid, 0600);
        memset(&peer, 0, sizeof(peer));
        cred_info_to_cred(&info, &peer);
        if (security_check(&peer, &sec, R_READ, 0, 0) != 0)
            exit(4);

        memset(&peer, 0, sizeof(peer));
        peer.uid = peer.euid = 1234;
        if (security_check(&peer, &sec, R_READ, 0, 0) != -EACCES)
            exit(5);

        ok = 'y';
        (void)write(result[1], &ok, 1);
        exit(0);
    }
    close(go[0]);
    close(result[1]);
    if (pid < 0)
        return 1;

    {
        mupix_ipc_msg_t msg;
        char c = 'g';

        ipc_msg_init(&msg, 0x1234);
        if (ipc_send_v2(ep, &msg) < 0)
        {
            (void)write(go[1], &c, 1);
            waitpid(pid, &status, 0);
            return 1;
        }
    }

    /*
     * The message is already queued with the old snapshot.  Change this
     * process's identity, then let the server look at the message.
     */
    CHECK(setuid(1234) == 0, "client setuid(1234) after send");
    {
        char c = 'g';
        (void)write(go[1], &c, 1);
    }
    (void)read(result[0], &ok, 1);
    waitpid(pid, &status, 0);

    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "server authorized the send-time identity");
    CHECK(ok == 'y', "server completed the snapshot checks");

    /* Leave the child state behind: this runs in a forked child anyway. */
    (void)setuid(0);
    close(ep);
    close(go[1]);
    close(result[0]);
    return failures ? 1 : 0;
}

int main(void)
{
    printf("ipccredtest: IPC peer credential snapshot\n");

    CHECK(run_child(case_no_message) == 0, "no message, no peer cred");
    CHECK(run_child(case_snapshot_wins) == 0, "snapshot is immutable");

    printf("ipccredtest: %s\n", failures ? "FAILED" : "PASSED");
    return failures ? 1 : 0;
}
