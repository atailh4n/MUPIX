// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/* Exercise the actual inherited registry capability and authenticated IPC. */
#include <errno.h>
#include <fcntl.h>
#include <ipc.h>
#include <stdint.h>
#include <stdio.h>
#include <svc_ipc.h>
#include <unistd.h>

static int failures;

static void check(int ok, const char *what)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static int fd_count(void)
{
    int count = 0;
    for (int fd = 0; fd < 64; fd++)
        if (fcntl(fd, F_GETFD, 0) >= 0)
            count++;
    return count;
}

int main(void)
{
    printf("svctest: userspace registry\n");
    int boot = service_registry_fd();
    mupix_ipc_msg_t m;
    ipc_msg_init(&m, 0);
    m.flags = IPC_FLAG_NONBLOCK;
    check(boot >= 3 && ipc_recv_v2(boot, &m) < 0 && errno == EACCES,
          "inherited discovery endpoint has no receive right");
    ipc_msg_init(&m, SVC_IPC_PROTO);
    m.words[0] = SVC_OP_LIST_DRVS;
    m.deadline_ns = 2000000000ULL;
    check(ipc_call_v2(boot, &m) == 0 && (int64_t)m.words[0] == -EACCES,
          "only the supervised driver manager may query driver processes");
    int fd = service_open("block", ACCESS_IPC_CALL);
    check(fd >= 0, "discover supervised block service");
    if (fd >= 0)
        close(fd);
    check(service_open("missing", ACCESS_IPC_CALL) < 0 && errno == ENOENT,
          "unknown name");
    int ep = endpoint_create();
    int second = endpoint_create();
    uint32_t first = 0, gen = 0, observed = 0;
    int page = shm_create(4096);
    check(page >= 0 && fcntl(page, F_ENDPOINT_STATUS, 0) < 0 && errno == EINVAL,
          "non-endpoint rejected");
    if (page >= 0)
        close(page);
    check(service_publish(ep, "bad/name", 1, &gen) < 0 && errno == EINVAL,
          "path components rejected");
    check(service_publish(ep, "0123456789012345678901234", 1, &gen) < 0 &&
          errno == ENAMETOOLONG, "long names rejected without truncation");
    check(service_publish(ep, "block", 1, &gen) < 0 && errno == EEXIST,
          "profile name is reserved");
    check(service_publish(ep, "svctest", 2, &first) == 0 && first,
          "publish version 2");
    check(service_publish(second, "svctest", 2, &gen) < 0 && errno == EEXIST,
          "second endpoint cannot take a live name");
    check(service_open("svctest", ACCESS_IPC_CALL) < 0 && errno == ENOTSUP,
          "wrong version");
    check(service_open_version("svctest", ACCESS_TRANSFER, 2, 0) < 0 && errno == EACCES,
          "transfer rights denied");
    fd = service_open_version("svctest", ACCESS_IPC_CALL, 2, &observed);
    check(fd >= 0 && first == observed, "lookup returns publication generation");
    if (fd >= 0)
        close(fd);
    int pid = fork();
    if (!pid)
    {
        if (service_unpublish("svctest", first) >= 0 || errno != EACCES)
            exit(1);
        if (setuid(1000) < 0)
            exit(2);
        /* No uid decides who may publish: the endpoint rights do.  The
         * child owns @second and may name it; it just cannot touch the
         * parent's registration. */
        if (service_publish(second, "child", 1, &gen) < 0)
            exit(3);
        if (service_unpublish("child", gen) < 0)
            exit(4);
        exit(0);
    }
    int st = -1;
    check(pid > 0 && waitpid(pid, &st, 0) == pid && !st,
          "different PID cannot remove; publishing is by endpoint rights");
    check(service_unpublish("svctest", first) == 0, "owner removes name");
    check(service_publish(second, "svctest", 1, &gen) == 0 && gen != first,
          "replacement has a fresh generation");
    check(service_unpublish("svctest", first) < 0 && errno == EACCES,
          "stale deletion refused");
    fd = service_open("svctest", ACCESS_IPC_CALL);
    check(fd >= 0, "new registration survives stale deletion");
    if (fd >= 0)
        close(fd);
    close(ep);
    close(second);
    check(service_open("svctest", ACCESS_IPC_CALL) < 0 && errno == ENOENT,
          "closing last receive handle retires the registration");

    int initial = fd_count();
    int cycles = 0;
    for (; cycles < 80; cycles++)
    {
        ep = endpoint_create();
        if (ep < 0 || service_publish(ep, "cycle", 1, &gen) < 0)
            break;
        fd = service_open("cycle", ACCESS_IPC_CALL);
        if (fd < 0)
            break;
        close(fd);
        close(ep);
    }
    check(cycles == 80 && fd_count() == initial, "80 replacements without descriptor growth");
    printf("svctest: %s (%d failure(s))\n", failures ? "FAIL" : "PASS", failures);
    return failures;
}
