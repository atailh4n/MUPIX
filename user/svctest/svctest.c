// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/svctest/svctest.c - service namespace test.
 *
 * Run from the shell, so it is itself a fork+exec child and proves both
 * halves of the model at once:
 *
 *   - no server endpoint is inherited: fds 7..10 are closed;
 *   - servers are still reachable by name: service_open("block") works.
 *
 * It also checks the namespace rules: a second object under a taken name
 * is EEXIST, re-publishing the same object is idempotent, a setuid child
 * cannot publish (EACCES), an unknown name is ENOENT, an unpublished name
 * disappears while its object lives on, and a name reopens the very same
 * endpoint object.
 *
 * Prints PASS/FAIL per check; the exit status is the number of failures.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int g_failures;

static int check(int ok, const char *what)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        g_failures++;
    return ok;
}

int main(void)
{
    int leaked = 0;
    int ep = -1;
    int ep2 = -1;
    int ep3 = -1;
    int st;

    printf("svctest: service namespace\n");

    /* 1. The shell's copies are FD_CLOEXEC: nothing was inherited. */
    for (int fd = 7; fd <= 10; fd++)
        if (fcntl(fd, F_GETFD, 0) >= 0)
            leaked++;
    check(leaked == 0, "no inherited server descriptor (fds 7..10 closed)");

    /* 2. Name-based discovery still reaches the block server. */
    ep = service_open("block", ACCESS_READ | ACCESS_WRITE);
    check(ep >= 0, "service_open(\"block\") succeeds");
    if (ep >= 0)
        close(ep);

    /* 3. An unknown name is ENOENT. */
    errno = 0;
    check(service_open("no-such-service", ACCESS_READ) < 0 && errno == ENOENT,
          "service_open of a missing name fails with ENOENT");

    /* 4. A second object cannot take a name that is in use. */
    ep2 = endpoint_create();
    errno = 0;
    check(ep2 >= 0 && object_publish(ep2, "block") < 0 && errno == EEXIST,
          "publishing another object as \"block\" fails with EEXIST");

    /* 5. Publish our own endpoint and reopen it by name. */
    check(ep2 >= 0 && object_publish(ep2, "svctest") == 0,
          "publish \"svctest\"");
    check(object_publish(ep2, "svctest") == 0,
          "publishing the same object again is idempotent");
    ep3 = service_open("svctest", ACCESS_READ | ACCESS_WRITE);
    check(ep3 >= 0, "service_open(\"svctest\") after publish");

    /* 6. The reopened descriptor is the published endpoint: a forked
     *    sender on ep3 reaches the parent's recv on ep2. */
    if (ep3 >= 0) {
        const int pid = fork();
        int got = 0;

        if (pid == 0) {
            send(ep3, 0x5A5A, 0, 0, 0, -1);
            exit(0);
        }
        if (pid > 0) {
            uintptr_t msg[4];
            int cap = -1;

            got = recv(ep2, msg, &cap) == 0 && msg[0] == 0x5A5A;
            if (cap >= 0)
                close(cap);
            wait(&st);
        }
        check(got, "the name reopens the same endpoint object");
        close(ep3);
    }

    /* 7. Unpublish: the name goes away, the object does not. */
    check(object_unpublish("svctest") == 0, "unpublish \"svctest\"");
    errno = 0;
    check(service_open("svctest", ACCESS_READ) < 0 && errno == ENOENT,
          "the unpublished name is gone");
    errno = 0;
    check(object_unpublish("svctest") < 0 && errno == ENOENT,
          "unpublishing twice fails with ENOENT");

    /* 8. Publishing is root-only: a setuid(1000) child is refused. */
    if (ep2 >= 0) {
        const int pid = fork();

        if (pid == 0) {
            if (setuid(1000) < 0)
                exit(98);
            errno = 0;
            exit(object_publish(ep2, "svctest-child") < 0 && errno == EACCES
                     ? 0 : 1);
        }
        st = -1;
        if (pid > 0)
            wait(&st);
        check(st == 0, "a non-root publisher fails with EACCES");
    }

    if (ep2 >= 0)
        close(ep2);

    printf("svctest: %s (%d failure(s))\n", g_failures ? "FAIL" : "PASS",
           g_failures);
    return g_failures;
}
