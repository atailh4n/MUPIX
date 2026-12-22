// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/svcctl/svcctl.c - Service Manager control CLI (MUPIX 0.7-B).
 *
 * Talks to persistent PID 1 over IPC v2 at /services/svc:
 *   svcctl list
 *   svcctl status <name>
 *   svcctl start <name>
 *   svcctl stop <name>
 *   svcctl restart <name>
 */
#include <errno.h>
#include <ipc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <svc_ipc.h>
#include <sys/mman.h>
#include <unistd.h>

static void usage(void)
{
    printf("usage: svcctl <list|status|start|stop|restart> [service]\n");
}

static int open_svc(void)
{
    int fd = service_open(SVC_SERVICE_NAME, ACCESS_IPC_CALL);
    if (fd < 0)
        printf("svcctl: cannot open /services/%s (errno %d)\n",
               SVC_SERVICE_NAME, errno);
    return fd;
}

static int cmd_list(int ep)
{
    int shm = shm_create(SVC_LIST_BUF_SZ);
    if (shm < 0)
    {
        printf("svcctl: shm_create failed (errno %d)\n", errno);
        return 1;
    }

    void *hint = mmap(0, SVC_LIST_BUF_SZ, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (hint == MAP_FAILED || munmap(hint, SVC_LIST_BUF_SZ) < 0 ||
        shm_map(shm, hint, SHM_WRITABLE) < 0)
    {
        close(shm);
        printf("svcctl: shm_map failed\n");
        return 1;
    }

    mupix_ipc_msg_t m;
    ipc_msg_init(&m, SVC_IPC_PROTO);
    m.words[0] = (uint64_t)SVC_OP_LIST | ((uint64_t)SVC_LIST_MAX << 32);
    m.cap_fd = shm;
    m.cap_rights = ACCESS_READ | ACCESS_WRITE;
    m.deadline_ns = 3000ULL * 1000000ULL;

    int rc = ipc_call_v2(ep, &m);
    if (rc < 0 || (int64_t)m.words[0] < 0)
    {
        printf("svcctl: list failed (rc=%d errno=%d status=%d)\n",
               rc, errno, (int)(int64_t)m.words[0]);
        shm_unmap(hint);
        close(shm);
        return 1;
    }

    const uint32_t count = (uint32_t)m.words[1];
    const mupix_svc_info_t *rows = (const mupix_svc_info_t *)hint;

    printf("NAME             STATE     PID   GEN  RESTARTS  PUBLISH\n");
    for (uint32_t i = 0; i < count && i < SVC_LIST_MAX; i++)
    {
        const mupix_svc_info_t *r = &rows[i];
        printf("%s", r->name);
        int pad = 17 - (int)strlen(r->name);
        while (pad-- > 0)
            putchar(' ');

        const char *st = svc_state_str(r->state);
        printf("%s", st);
        pad = 10 - (int)strlen(st);
        while (pad-- > 0)
            putchar(' ');

        if (r->pid > 0)
            printf("%d", (int)r->pid);
        else
            printf("-");
        printf("     %d    %d         %s\n",
               (int)r->generation, (int)r->restarts,
               r->publish[0] ? r->publish : "-");
    }

    shm_unmap(hint);
    close(shm);
    return 0;
}

static int cmd_named(int ep, uint32_t op, const char *name)
{
    mupix_ipc_msg_t m;
    ipc_msg_init(&m, SVC_IPC_PROTO);
    m.words[0] = (uint64_t)op;
    svc_ipc_pack_name(m.words, name);
    m.deadline_ns = 3000ULL * 1000000ULL;

    if (ipc_call_v2(ep, &m) < 0)
    {
        printf("svcctl: IPC failed (errno %d)\n", errno);
        return 1;
    }
    const int status = (int)(int64_t)m.words[0];
    if (status < 0)
    {
        printf("svcctl: %s failed (errno %d)\n", name, -status);
        return 1;
    }

    if (op == SVC_OP_STATUS)
    {
        const uint32_t state = (uint32_t)m.words[1];
        const int32_t pid = (int32_t)(uint32_t)(m.words[1] >> 32);
        const uint32_t gen = (uint32_t)m.words[2];
        const uint32_t restarts = (uint32_t)m.words[3];
        const uint32_t err = (uint32_t)(m.words[3] >> 32);

        printf("%s: state=%s pid=%d gen=%d restarts=%d error=%s\n",
               name, svc_state_str(state), (int)pid, (int)gen,
               (int)restarts, svc_error_str(err));
    }
    else
    {
        printf("svcctl: %s ok\n", name);
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2)
    {
        usage();
        return 1;
    }

    int ep = open_svc();
    if (ep < 0)
        return 1;

    int rc = 1;
    if (strcmp(argv[1], "list") == 0)
        rc = cmd_list(ep);
    else if (strcmp(argv[1], "status") == 0 && argc >= 3)
        rc = cmd_named(ep, SVC_OP_STATUS, argv[2]);
    else if (strcmp(argv[1], "start") == 0 && argc >= 3)
        rc = cmd_named(ep, SVC_OP_START, argv[2]);
    else if (strcmp(argv[1], "stop") == 0 && argc >= 3)
        rc = cmd_named(ep, SVC_OP_STOP, argv[2]);
    else if (strcmp(argv[1], "restart") == 0 && argc >= 3)
        rc = cmd_named(ep, SVC_OP_RESTART, argv[2]);
    else
        usage();

    close(ep);
    return rc;
}
