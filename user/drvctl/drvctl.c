// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/drvctl/drvctl.c - Driver Manager CLI (MUPIX 0.7-D).
 *
 * Talks to /services/drvmgr over IPC v2:
 *   drvctl list            show discovered devices and their driver bindings
 *   drvctl drivers         show loaded driver manifests from /drivers.conf
 *   drvctl rescan          force full kernel device_list resync & match pass
 *   drvctl unbind <dev_id> stop driver and mark device manually unbound
 *   drvctl rebind <dev_id> clear manual/failed state and retry binding
 */
#include <drv_ipc.h>
#include <errno.h>
#include <ipc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static void usage(void)
{
    printf("usage: drvctl <list|drivers|rescan|unbind <id>|rebind <id>>\n");
}

static void print_pad(const char *s, int width)
{
    printf("%s", s);
    int pad = width - (int)strlen(s);
    do {
        putchar(' ');
    } while (--pad > 0);
}

static int open_drvmgr(void)
{
    int fd = service_open(DRV_SERVICE_NAME, ACCESS_IPC_CALL);
    if (fd < 0)
        printf("drvctl: cannot open /services/%s (errno %d)\n",
               DRV_SERVICE_NAME, errno);
    return fd;
}

static int cmd_list(int ep)
{
    int shm = shm_create(DRV_LIST_BUF_SZ);
    if (shm < 0)
    {
        printf("drvctl: shm_create failed (errno %d)\n", errno);
        return 1;
    }

    void *hint = mmap(0, DRV_LIST_BUF_SZ, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (hint == MAP_FAILED || munmap(hint, DRV_LIST_BUF_SZ) < 0 ||
        shm_map(shm, hint, SHM_WRITABLE) < 0)
    {
        close(shm);
        printf("drvctl: shm_map failed\n");
        return 1;
    }

    mupix_ipc_msg_t m;
    ipc_msg_init(&m, DRV_IPC_PROTO);
    m.words[0] = (uint64_t)DRV_OP_LIST_BINDINGS |
                 ((uint64_t)DRV_MAX_BINDINGS << 32);
    m.cap_fd = shm;
    m.cap_rights = ACCESS_READ | ACCESS_WRITE;
    m.deadline_ns = 3000ULL * 1000000ULL;

    int rc = ipc_call_v2(ep, &m);
    if (rc < 0 || (int64_t)m.words[0] < 0)
    {
        printf("drvctl: list failed (rc=%d errno=%d status=%d)\n",
               rc, errno, (int)(int64_t)m.words[0]);
        shm_unmap(hint);
        close(shm);
        return 1;
    }

    const uint32_t count = (uint32_t)m.words[1];
    const mupix_drv_binding_info_t *rows =
        (const mupix_drv_binding_info_t *)hint;

    printf("ID  GEN  DEVICE            BUS          KIND   ID:VID/DID   STATE       DRIVER          PID\n");
    for (uint32_t i = 0; i < count && i < DRV_MAX_BINDINGS; i++)
    {
        const mupix_drv_binding_info_t *r = &rows[i];
        printf("%u   %u    ", (unsigned)r->dev_id, (unsigned)r->dev_gen);
        print_pad(r->dev_name, 18);
        print_pad(drv_bus_str(r->bus_type), 13);
        print_pad(drv_kind_str(r->kind), 7);
        printf("%x:%x  ", (unsigned)r->vendor_id, (unsigned)r->device_id);
        print_pad(drv_bind_state_str(r->bind_state), 12);
        print_pad(r->driver_name[0] ? r->driver_name : "-", 16);
        if (r->driver_pid > 0)
            printf("%d", (int)r->driver_pid);
        else
            printf("-");
        if (r->last_error != DRV_ERR_NONE)
            printf(" (%s)", drv_error_str(r->last_error));
        printf("\n");
    }

    shm_unmap(hint);
    close(shm);
    return 0;
}

static int cmd_drivers(int ep)
{
    int shm = shm_create(DRV_LIST_BUF_SZ);
    if (shm < 0)
    {
        printf("drvctl: shm_create failed (errno %d)\n", errno);
        return 1;
    }

    void *hint = mmap(0, DRV_LIST_BUF_SZ, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (hint == MAP_FAILED || munmap(hint, DRV_LIST_BUF_SZ) < 0 ||
        shm_map(shm, hint, SHM_WRITABLE) < 0)
    {
        close(shm);
        printf("drvctl: shm_map failed\n");
        return 1;
    }

    mupix_ipc_msg_t m;
    ipc_msg_init(&m, DRV_IPC_PROTO);
    m.words[0] = (uint64_t)DRV_OP_LIST_DRIVERS |
                 ((uint64_t)DRV_MAX_MANIFESTS << 32);
    m.cap_fd = shm;
    m.cap_rights = ACCESS_READ | ACCESS_WRITE;
    m.deadline_ns = 3000ULL * 1000000ULL;

    int rc = ipc_call_v2(ep, &m);
    if (rc < 0 || (int64_t)m.words[0] < 0)
    {
        printf("drvctl: drivers failed (rc=%d errno=%d status=%d)\n",
               rc, errno, (int)(int64_t)m.words[0]);
        shm_unmap(hint);
        close(shm);
        return 1;
    }

    const uint32_t count = (uint32_t)m.words[1];
    const mupix_drv_manifest_info_t *rows =
        (const mupix_drv_manifest_info_t *)hint;

    printf("DRIVER            BUS          PRIO  SDK   ENABLED  BOUND  EXEC\n");
    for (uint32_t i = 0; i < count && i < DRV_MAX_MANIFESTS; i++)
    {
        const mupix_drv_manifest_info_t *r = &rows[i];
        print_pad(r->name, 18);
        print_pad(drv_bus_str(r->bus_type), 13);
        printf("%u   %u..%u   %s      %u      %s\n",
               (unsigned)r->priority, (unsigned)r->sdk_min,
               (unsigned)r->sdk_max,
               (r->flags & DRV_MANIFEST_ENABLED) ? "yes" : "no ",
               (unsigned)r->bound_count, r->exec_path);
    }

    shm_unmap(hint);
    close(shm);
    return 0;
}

static int cmd_simple(int ep, uint32_t op, uint32_t dev_id, const char *label)
{
    mupix_ipc_msg_t m;
    ipc_msg_init(&m, DRV_IPC_PROTO);
    m.words[0] = (uint64_t)op | ((uint64_t)dev_id << 32);
    m.deadline_ns = 3000ULL * 1000000ULL;

    if (ipc_call_v2(ep, &m) < 0)
    {
        printf("drvctl: %s IPC failed (errno %d)\n", label, errno);
        return 1;
    }
    const int status = (int)(int64_t)m.words[0];
    if (status < 0)
    {
        printf("drvctl: %s failed (errno %d)\n", label, -status);
        return 1;
    }
    if (op == DRV_OP_RESCAN)
        printf("drvctl: rescan ok (%u devices, seq %u)\n",
               (unsigned)m.words[1], (unsigned)m.words[2]);
    else
        printf("drvctl: %s dev_id=%u ok\n", label, (unsigned)dev_id);
    return 0;
}

static int parse_uint(const char *s)
{
    int val = 0;

    if (!s || *s < '0' || *s > '9')
        return -1;
    while (*s >= '0' && *s <= '9')
    {
        val = val * 10 + (*s - '0');
        s++;
    }
    return *s == '\0' ? val : -1;
}

int main(int argc, char **argv)
{
    const char *cmd = argc >= 2 ? argv[1] : "list";
    int ep = open_drvmgr();
    if (ep < 0)
        return 1;

    int rc = 1;
    if (strcmp(cmd, "list") == 0)
    {
        rc = cmd_list(ep);
    }
    else if (strcmp(cmd, "drivers") == 0)
    {
        rc = cmd_drivers(ep);
    }
    else if (strcmp(cmd, "rescan") == 0)
    {
        rc = cmd_simple(ep, DRV_OP_RESCAN, 0, "rescan");
    }
    else if (strcmp(cmd, "unbind") == 0 && argc >= 3)
    {
        int id = parse_uint(argv[2]);
        if (id <= 0)
            usage();
        else
            rc = cmd_simple(ep, DRV_OP_UNBIND, (uint32_t)id, "unbind");
    }
    else if (strcmp(cmd, "rebind") == 0 && argc >= 3)
    {
        int id = parse_uint(argv[2]);
        if (id <= 0)
            usage();
        else
            rc = cmd_simple(ep, DRV_OP_REBIND, (uint32_t)id, "rebind");
    }
    else
    {
        usage();
    }

    close(ep);
    return rc;
}
