// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/drvmgr/drvmgr.c - Userspace Driver Manager service (MUPIX 0.7-D).
 *
 * Launched by persistent PID 1 as a native proto=ipc2 service:
 *   argv[1] = server IPC v2 receive endpoint fd (/services/drvmgr)
 *   argv[2] = PID 1 /services/svc IPC_CALL endpoint fd
 *   argv[3] = service id assigned by PID 1
 *   argv[4] = service generation assigned by PID 1
 *
 * Responsibilities (DRIVER_MODEL.md):
 *   - Loads declarative driver manifests from /drivers.conf.
 *   - Discovers active devices via device_list() + monotonic device_poll_event()
 *     (resyncing automatically on -ERANGE ring overflow).
 *   - Selects a deterministic driver candidate (exact-id > vendor > class >
 *     kind, tie-broken by priority; ambiguous ties stay unbound).
 *   - Exclusively claims matched devices via device_claim() and asks PID 1
 *     (SVC_OP_SPAWN_DRV) to launch driver instances with the restricted claim
 *     capability, supervising bind readiness, timeouts, crashes, and removals.
 *   - Serves /services/drvmgr IPC v2 control & inspection calls for drvctl
 *     and driver instances.
 */
#include <device.h>
#include <drv_ipc.h>
#include <errno.h>
#include <fcntl.h>
#include <ipc.h>
#include <log.h>
#include <log_service.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <svc_ipc.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "drvmgr_core.h"

#define DRIVERS_CONF_MAX 8192

static drvmgr_t g_mgr;
static int g_srv_ep = -1;
static int g_ctl_ep = -1;
static void *g_list_window = 0;
static log_service_t g_log;

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static uint64_t monotonic_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0 || ts.tv_sec < 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000ULL +
           (uint64_t)((uint32_t)ts.tv_nsec / 1000000u);
}

static void drvmgr_log(void *ctx, const char *msg)
{
    (void)ctx;
    if (!msg)
        return;
    printf("[drvmgr] %s\n", msg);
    (void)log_service_note(&g_log, LOG_SEV_INFO, 0, 0, "%s", msg);
}

/* Structured device/service events from drvmgr_core (plan 00 L12). */
static void drvmgr_audit(void *ctx, uint16_t event_id, int32_t error,
                         const char *msg)
{
    (void)ctx;
    (void)log_service_event(&g_log, event_id, error, "%s",
                            msg ? msg : "");
}

static int reserve_list_window(void)
{
    void *hint = mmap(0, DRV_LIST_BUF_SZ, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (hint == MAP_FAILED)
        return -1;
    if (munmap(hint, DRV_LIST_BUF_SZ) < 0)
        return -1;
    g_list_window = hint;
    return 0;
}

static int err_or_eio(void)
{
    return errno > 0 ? -errno : -EIO;
}

/* ------------------------------------------------------------------ */
/* OS operations vtable for drvmgr_core                                */
/* ------------------------------------------------------------------ */

static int ops_device_list(void *ctx, mupix_device_info_t *buf, uint32_t max,
                           uint64_t *seq_out)
{
    (void)ctx;
    errno = 0;
    const int n = device_list(buf, max, seq_out);
    return n < 0 ? err_or_eio() : n;
}

static int ops_poll_event(void *ctx, uint64_t *after_seq_inout,
                          mupix_device_event_t *ev_out)
{
    (void)ctx;
    errno = 0;
    const int rc = device_poll_event(after_seq_inout, ev_out);
    return rc < 0 ? err_or_eio() : 0;
}

static int ops_device_claim(void *ctx, uint32_t dev_id, uint32_t expected_gen,
                            uint32_t access, uint32_t *owner_gen_out)
{
    (void)ctx;
    errno = 0;
    const int fd = device_claim(dev_id, expected_gen, access, owner_gen_out);
    return fd < 0 ? err_or_eio() : fd;
}

static int ops_device_release(void *ctx, int claim_fd)
{
    (void)ctx;
    errno = 0;
    const int rc = device_release(claim_fd);
    return rc < 0 ? err_or_eio() : 0;
}

static void ops_close_fd(void *ctx, int fd)
{
    (void)ctx;
    if (fd >= 0)
        close(fd);
}

static int ops_spawn_driver(void *ctx, const drv_manifest_t *drv,
                            const mupix_device_info_t *dev, int claim_fd,
                            uint32_t owner_gen, int *out_pid)
{
    mupix_ipc_msg_t m;

    (void)ctx;
    if (g_ctl_ep < 0 || !drv || !dev || claim_fd < 0 || !out_pid)
        return -EINVAL;

    ipc_msg_init(&m, SVC_IPC_PROTO);
    m.words[0] = svc_spawn_drv_word0(dev->dev_id, dev->dev_gen);
    svc_ipc_pack_drv_exec(m.words, owner_gen, drv->exec_path);
    m.cap_fd = claim_fd;
    m.cap_rights = ACCESS_READ | ACCESS_WRITE | ACCESS_TRANSFER;
    m.deadline_ns = 3000ULL * 1000000ULL;

    errno = 0;
    if (ipc_call_v2(g_ctl_ep, &m) < 0)
        return err_or_eio();

    const int status = (int)(int64_t)m.words[0];
    if (status < 0)
        return status;

    *out_pid = (int)(uint32_t)m.words[1];
    return 0;
}

static int ops_stop_driver(void *ctx, int pid, int force)
{
    mupix_ipc_msg_t m;

    (void)ctx;
    if (g_ctl_ep < 0 || pid <= 0)
        return -EINVAL;

    ipc_msg_init(&m, SVC_IPC_PROTO);
    m.words[0] = (uint64_t)SVC_OP_STOP_DRV | ((uint64_t)(uint32_t)pid << 32);
    m.words[1] = force ? 1ULL : 0ULL;
    m.deadline_ns = 2000ULL * 1000000ULL;

    errno = 0;
    if (ipc_call_v2(g_ctl_ep, &m) < 0)
        return err_or_eio();
    return (int)(int64_t)m.words[0];
}

static int ops_poll_driver_pid(void *ctx, int pid, int *out_exit_status)
{
    mupix_ipc_msg_t m;

    (void)ctx;
    if (g_ctl_ep < 0 || pid <= 0)
        return SVC_DRV_STATE_UNKNOWN;

    ipc_msg_init(&m, SVC_IPC_PROTO);
    m.words[0] = (uint64_t)SVC_OP_DRV_STATUS | ((uint64_t)(uint32_t)pid << 32);
    m.deadline_ns = 2000ULL * 1000000ULL;

    if (ipc_call_v2(g_ctl_ep, &m) < 0 || (int64_t)m.words[0] < 0)
        return SVC_DRV_STATE_UNKNOWN;

    const uint32_t state = (uint32_t)m.words[1];
    if (state == SVC_DRV_STATE_EXITED && out_exit_status)
        *out_exit_status = (int)(int64_t)m.words[2];
    return (int)state;
}

static int ops_list_drivers(void *ctx, mupix_svc_drv_info_t *buf, uint32_t max)
{
    mupix_ipc_msg_t m;

    (void)ctx;
    if (g_ctl_ep < 0 || !buf || max == 0 || !g_list_window)
        return -EINVAL;

    if (max > SVC_DRV_LIST_MAX)
        max = SVC_DRV_LIST_MAX;

    const int shm = shm_create(SVC_LIST_BUF_SZ);
    if (shm < 0)
        return err_or_eio();

    ipc_msg_init(&m, SVC_IPC_PROTO);
    m.words[0] = (uint64_t)SVC_OP_LIST_DRVS | ((uint64_t)max << 32);
    m.cap_fd = shm;
    m.cap_rights = ACCESS_READ | ACCESS_WRITE;
    m.deadline_ns = 2000ULL * 1000000ULL;

    errno = 0;
    if (ipc_call_v2(g_ctl_ep, &m) < 0 || (int64_t)m.words[0] < 0)
    {
        close(shm);
        return -EIO;
    }

    uint32_t count = (uint32_t)m.words[1];
    if (count > max)
        count = max;

    if (count > 0)
    {
        if (shm_map(shm, g_list_window, 0) < 0)
        {
            close(shm);
            return err_or_eio();
        }
        memcpy(buf, g_list_window, (size_t)count * sizeof(mupix_svc_drv_info_t));
        shm_unmap(g_list_window);
    }

    close(shm);
    return (int)count;
}

static const drvmgr_ops_t g_drvmgr_ops = {
    .device_list     = ops_device_list,
    .poll_event      = ops_poll_event,
    .device_claim    = ops_device_claim,
    .device_release  = ops_device_release,
    .close_fd        = ops_close_fd,
    .spawn_driver    = ops_spawn_driver,
    .stop_driver     = ops_stop_driver,
    .poll_driver_pid = ops_poll_driver_pid,
    .list_drivers    = ops_list_drivers,
    .log             = drvmgr_log,
    .audit           = drvmgr_audit,
};

/* ------------------------------------------------------------------ */
/* Manifest loading (/drivers.conf)                                    */
/* ------------------------------------------------------------------ */

static void load_driver_manifests(drvmgr_t *mgr)
{
    static char buf[DRIVERS_CONF_MAX];
    int fd = open("/drivers.conf", O_RDONLY);
    if (fd < 0)
        fd = open("drivers.conf", O_RDONLY);
    if (fd < 0)
    {
        drvmgr_log(0, "no /drivers.conf found; tracking devices with 0 manifests");
        return;
    }

    int total = 0;
    while (total < (int)sizeof(buf) - 1)
    {
        const int n = read(fd, buf + total, (int)sizeof(buf) - 1 - total);
        if (n <= 0)
            break;
        total += n;
    }
    close(fd);
    buf[total] = '\0';

    if (total > 0)
        (void)drvmgr_parse_manifests(mgr, buf, (size_t)total);
}

/* ------------------------------------------------------------------ */
/* IPC v2 /services/drvmgr request handler                             */
/* ------------------------------------------------------------------ */

/*
 * Administrative operations (rescan, unbind, rebind) change the driver
 * lifecycle, so they require CAP_DRIVER_CONTROL from the kernel-certified
 * peer credential -- the endpoint DAC alone (0600, drvmgr-owned) is not
 * an authority grant.  Read-only list/ping calls stay open to any client
 * that can reach the endpoint.
 */
static int admin_check(const mupix_ipc_msg_t *req)
{
    cred_info_t ci;

    if (ipc_peer_cred(req, &ci) < 0)
        return -EACCES;
    if ((ci.cap_effective & CAP_DRIVER_CONTROL) == 0)
        return -EPERM;
    return 0;
}

static void handle_request(drvmgr_t *mgr, const mupix_ipc_msg_t *req,
                           uint64_t now_ms)
{
    mupix_ipc_msg_t rep;
    ipc_msg_init(&rep, DRV_IPC_PROTO);

    if (req->proto != DRV_IPC_PROTO)
    {
        rep.words[0] = (uint64_t)(int64_t)(-EINVAL);
        if (req->cap_fd >= 0)
            close(req->cap_fd);
        ipc_reply_v2(&rep);
        return;
    }

    const uint32_t op = (uint32_t)req->words[0];

    switch (op)
    {
    case DRV_OP_PING:
    {
        uint32_t tracked = 0, bound = 0;
        drvmgr_counts(mgr, &tracked, &bound);
        rep.words[0] = 0;
        rep.words[1] = (uint64_t)(uint32_t)getpid() |
                       ((uint64_t)mgr->manifest_count << 32);
        rep.words[2] = (uint64_t)tracked | ((uint64_t)bound << 32);
        rep.words[3] = mgr->last_seq;
        break;
    }

    case DRV_OP_LIST_DRIVERS:
    {
        uint32_t max = (uint32_t)(req->words[0] >> 32);
        if (max == 0 || max > DRV_MAX_MANIFESTS)
            max = DRV_MAX_MANIFESTS;

        if (req->cap_fd < 0 || !g_list_window)
        {
            rep.words[0] = (uint64_t)(int64_t)(-EINVAL);
            break;
        }
        const int sz = shm_size(req->cap_fd);
        if (sz < 0 || (uint32_t)sz < sizeof(mupix_drv_manifest_info_t) ||
            (uint32_t)sz > DRV_LIST_BUF_SZ)
        {
            rep.words[0] = (uint64_t)(int64_t)(-EINVAL);
            break;
        }
        uint32_t cap = (uint32_t)sz / (uint32_t)sizeof(mupix_drv_manifest_info_t);
        if (max > cap)
            max = cap;

        if (shm_map(req->cap_fd, g_list_window, SHM_WRITABLE) < 0)
        {
            rep.words[0] = (uint64_t)(int64_t)(-EACCES);
            break;
        }
        const uint32_t count = drvmgr_snapshot_manifests(
            mgr, (mupix_drv_manifest_info_t *)g_list_window, max);
        shm_unmap(g_list_window);
        rep.words[0] = 0;
        rep.words[1] = (uint64_t)count;
        break;
    }

    case DRV_OP_LIST_BINDINGS:
    {
        uint32_t max = (uint32_t)(req->words[0] >> 32);
        if (max == 0 || max > DRV_MAX_BINDINGS)
            max = DRV_MAX_BINDINGS;

        if (req->cap_fd < 0 || !g_list_window)
        {
            rep.words[0] = (uint64_t)(int64_t)(-EINVAL);
            break;
        }
        const int sz = shm_size(req->cap_fd);
        if (sz < 0 || (uint32_t)sz < sizeof(mupix_drv_binding_info_t) ||
            (uint32_t)sz > DRV_LIST_BUF_SZ)
        {
            rep.words[0] = (uint64_t)(int64_t)(-EINVAL);
            break;
        }
        uint32_t cap = (uint32_t)sz / (uint32_t)sizeof(mupix_drv_binding_info_t);
        if (max > cap)
            max = cap;

        if (shm_map(req->cap_fd, g_list_window, SHM_WRITABLE) < 0)
        {
            rep.words[0] = (uint64_t)(int64_t)(-EACCES);
            break;
        }
        const uint32_t count = drvmgr_snapshot_bindings(
            mgr, (mupix_drv_binding_info_t *)g_list_window, max);
        shm_unmap(g_list_window);
        rep.words[0] = 0;
        rep.words[1] = (uint64_t)count;
        rep.words[2] = mgr->last_seq;
        break;
    }

    case DRV_OP_BIND_REPORT:
    {
        const uint32_t dev_id = (uint32_t)(req->words[0] >> 32);
        const uint32_t dev_gen = (uint32_t)req->words[1];
        const uint32_t owner_gen = (uint32_t)(req->words[1] >> 32);
        const int status = (int)(int64_t)req->words[2];
        const int rc = drvmgr_handle_bind_report(mgr, dev_id, dev_gen,
                                                 owner_gen, (int)ipc_peer_pid(req),
                                                 status, now_ms);
        rep.words[0] = (uint64_t)(int64_t)rc;
        break;
    }

    case DRV_OP_RESCAN:
    {
        const int auth = admin_check(req);
        if (auth < 0)
        {
            rep.words[0] = (uint64_t)(int64_t)auth;
            break;
        }
        const int n = drvmgr_resync(mgr, now_ms);
        if (n >= 0)
            drvmgr_step(mgr, now_ms);
        rep.words[0] = (uint64_t)(int64_t)(n < 0 ? n : 0);
        rep.words[1] = n >= 0 ? (uint64_t)n : 0;
        rep.words[2] = mgr->last_seq;
        break;
    }

    case DRV_OP_UNBIND:
    {
        const int auth = admin_check(req);
        if (auth < 0)
        {
            rep.words[0] = (uint64_t)(int64_t)auth;
            break;
        }
        const uint32_t dev_id = (uint32_t)(req->words[0] >> 32);
        const int rc = drvmgr_cmd_unbind(mgr, dev_id, now_ms);
        rep.words[0] = (uint64_t)(int64_t)rc;
        break;
    }

    case DRV_OP_REBIND:
    {
        const int auth = admin_check(req);
        if (auth < 0)
        {
            rep.words[0] = (uint64_t)(int64_t)auth;
            break;
        }
        const uint32_t dev_id = (uint32_t)(req->words[0] >> 32);
        const int rc = drvmgr_cmd_rebind(mgr, dev_id, now_ms);
        rep.words[0] = (uint64_t)(int64_t)rc;
        break;
    }

    default:
        rep.words[0] = (uint64_t)(int64_t)(-ENOSYS);
        break;
    }

    if (req->cap_fd >= 0)
        close(req->cap_fd);
    ipc_reply_v2(&rep);
}

static int notify_pid1_ready(uint32_t svc_id, uint32_t svc_gen)
{
    mupix_ipc_msg_t m;

    if (g_ctl_ep < 0)
        return -1;

    ipc_msg_init(&m, SVC_IPC_PROTO);
    m.words[0] = (uint64_t)SVC_OP_READY | ((uint64_t)svc_id << 32);
    m.words[1] = (uint64_t)svc_gen;
    m.words[2] = 1u; /* proto_version */
    m.deadline_ns = 3000ULL * 1000000ULL;

    if (ipc_call_v2(g_ctl_ep, &m) < 0)
        return -1;
    return (int)(int64_t)m.words[0];
}

static int parse_int(const char *s)
{
    int sign = 1;
    int val = 0;

    if (!s)
        return -1;
    if (*s == '-')
    {
        sign = -1;
        s++;
    }
    if (*s < '0' || *s > '9')
        return -1;
    while (*s >= '0' && *s <= '9')
    {
        val = val * 10 + (*s - '0');
        s++;
    }
    return val * sign;
}

int main(int argc, char **argv)
{
    if (argc < 5)
    {
        drvmgr_log(0, "must be started by PID 1 (proto=ipc2)");
        return 1;
    }

    g_srv_ep = parse_int(argv[1]);
    g_ctl_ep = parse_int(argv[2]);
    const int svc_id_i = parse_int(argv[3]);
    const int svc_gen_i = parse_int(argv[4]);
    const uint32_t svc_id = svc_id_i >= 0 ? (uint32_t)svc_id_i : 0u;
    const uint32_t svc_gen = svc_gen_i >= 0 ? (uint32_t)svc_gen_i : 0u;

    if (g_srv_ep < 0 || g_ctl_ep < 0)
        return 1;

    (void)log_service_open(&g_log, "drvmgr");

    (void)reserve_list_window();

    drvmgr_init(&g_mgr, MUPIX_DRV_SDK_VERSION, &g_drvmgr_ops, 0);
    load_driver_manifests(&g_mgr);
    (void)drvmgr_resync(&g_mgr, monotonic_ms());
    /* PID 1 publishes our endpoint on READY. Drivers need it to report
     * successful binding, so start them only after the handshake. */
    if (notify_pid1_ready(svc_id, svc_gen) < 0)
    {
        drvmgr_log(0, "SVC_OP_READY handshake rejected by PID 1");
        return 1;
    }

    for (;;)
    {
        drvmgr_step(&g_mgr, monotonic_ms());

        /* Several drivers can finish binding together. Drain queued reports
         * before the next timeout scan, without starving device events. */
        for (unsigned i = 0; i < DRV_MAX_BINDINGS; i++)
        {
            mupix_ipc_msg_t req;
            ipc_msg_init(&req, 0);
            req.flags = IPC_FLAG_PEER;
            if (i == 0)
                req.deadline_ns = 25ULL * 1000000ULL;
            else
                req.flags |= IPC_FLAG_NONBLOCK;
            if (ipc_recv_v2(g_srv_ep, &req) < 0)
                break;
            handle_request(&g_mgr, &req, monotonic_ms());
        }
    }

    return 0;
}
