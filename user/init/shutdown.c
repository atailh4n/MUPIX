// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/init/shutdown.c - PID 1 shutdown coordinator (plan 0.10-03 §3.8).
 *
 * shutdown_run() is the portable phase machine: every action goes through
 * a shutdown_ops_t vtable, so the exact order and the error policy run the
 * same in PID 1 and in tests/test_shutdown.c.  init_shutdown_run() binds
 * that machine to the real services (svcmgr, fssrv, blksrv, drvmgr,
 * device_list, power syscalls) and is compiled out of the host test.
 *
 * Error policy (B15/B16):
 *   - a failed FS sync refuses S5 unless --force was given,
 *   - a failed block flush does the same,
 *   - an unmount -EBUSY only warns (the data is already on disk),
 *   - stop timeouts escalate to SIGKILL and continue,
 *   - quarantined devices are recorded and do not block S5.
 */
#include "shutdown.h"

#include <errno.h>
#include <log.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Small formatting helpers (MUPIX libc has no snprintf)               */
/* ------------------------------------------------------------------ */

static void sd_append_str(char *dst, size_t cap, const char *src)
{
    size_t len = 0;

    if (!dst || cap == 0)
        return;
    while (len + 1 < cap && dst[len] != '\0')
        len++;
    while (len + 1 < cap && src && *src)
        dst[len++] = *src++;
    dst[len] = '\0';
}

static void sd_append_u32(char *dst, size_t cap, uint32_t val)
{
    char tmp[12];
    int n = 0;

    if (val == 0)
    {
        sd_append_str(dst, cap, "0");
        return;
    }
    while (val > 0 && n < (int)sizeof(tmp) - 1)
    {
        tmp[n++] = (char)('0' + (val % 10u));
        val /= 10u;
    }
    while (n > 0)
    {
        char one[2] = { tmp[--n], '\0' };
        sd_append_str(dst, cap, one);
    }
}

static void sd_append_i32(char *dst, size_t cap, int32_t val)
{
    if (val < 0)
    {
        sd_append_str(dst, cap, "-");
        sd_append_u32(dst, cap, (uint32_t)(-(int64_t)val));
    }
    else
    {
        sd_append_u32(dst, cap, (uint32_t)val);
    }
}

/* ------------------------------------------------------------------ */
/* Portable phase machine                                             */
/* ------------------------------------------------------------------ */

int shutdown_request_valid(uint32_t mode, uint32_t flags)
{
    if (mode != SVC_POWER_OFF && mode != SVC_POWER_REBOOT &&
        mode != SVC_POWER_QUIESCE)
        return 0;
    if ((flags & ~(uint32_t)SVC_POWER_F_FORCE) != 0)
        return 0;
    return 1;
}

static uint16_t phase_event(uint32_t phase)
{
    switch (phase)
    {
    case SVC_POWER_PHASE_REQUESTED:     return LOG_EVENT_SHUTDOWN_REQUEST;
    case SVC_POWER_PHASE_FREEZE:        return LOG_EVENT_SHUTDOWN_FREEZE;
    case SVC_POWER_PHASE_SESSIONS_DOWN: return LOG_EVENT_SHUTDOWN_SESSION;
    case SVC_POWER_PHASE_SYNC:          return LOG_EVENT_SHUTDOWN_SYNC;
    case SVC_POWER_PHASE_UNMOUNT:       return LOG_EVENT_SHUTDOWN_UNMOUNT;
    case SVC_POWER_PHASE_STOP_FS:       return LOG_EVENT_SHUTDOWN_STOP_FS;
    case SVC_POWER_PHASE_FLUSH_BLOCK:   return LOG_EVENT_SHUTDOWN_FLUSH;
    case SVC_POWER_PHASE_STOP_BLOCK:    return LOG_EVENT_SHUTDOWN_STOP_BLOCK;
    case SVC_POWER_PHASE_UNBIND:        return LOG_EVENT_SHUTDOWN_UNBIND;
    case SVC_POWER_PHASE_DMA_VERIFY:    return LOG_EVENT_SHUTDOWN_DMA;
    case SVC_POWER_PHASE_FINAL_LOG:     return LOG_EVENT_SHUTDOWN_FINAL;
    default:                           return LOG_EVENT_SHUTDOWN_POWER;
    }
}

static void phase_log(shutdown_t *sd, const shutdown_ops_t *ops, void *ctx,
                      uint32_t phase, int32_t status, const char *detail)
{
    sd->last_phase = phase;
    if (ops->log)
        ops->log(ctx, phase, phase_event(phase), status, detail);
}

static int budget_expired(const shutdown_t *sd, const shutdown_ops_t *ops,
                          void *ctx)
{
    if (!ops->now_ms)
        return 0;
    return ops->now_ms(ctx) - sd->started_ms >= SHUTDOWN_BUDGET_MS;
}

static int finish(shutdown_t *sd, shutdown_result_t *result, int32_t status)
{
    sd->active = 0;
    result->status = status;
    result->last_phase = sd->last_phase;
    result->stopped_services = sd->stopped;
    result->unbound_drivers = sd->unbound;
    result->synced_volumes = sd->synced;
    result->quarantine_devices = sd->quarantine;
    return status;
}

int shutdown_run(shutdown_t *sd, const shutdown_ops_t *ops, void *ctx,
                 uint32_t mode, uint32_t flags, uint32_t requester_pid,
                 shutdown_result_t *result)
{
    uint32_t ids[SHUTDOWN_MAX_VOLUMES];
    uint32_t nvol = 0;
    int32_t abort_status = 0;
    int sync_error = 0;
    const int force = (flags & SVC_POWER_F_FORCE) != 0;
    int rc;

    if (!sd || !ops || !result)
        return -EINVAL;
    memset(result, 0, sizeof(*result));
    memset(sd, 0, sizeof(*sd));
    sd->mode = mode;
    sd->flags = flags;
    sd->requester_pid = requester_pid;
    sd->active = 1;
    sd->phase = SVC_POWER_PHASE_REQUESTED;
    sd->started_ms = ops->now_ms ? ops->now_ms(ctx) : 0;

    if (!shutdown_request_valid(mode, flags))
    {
        phase_log(sd, ops, ctx, SVC_POWER_PHASE_REQUESTED, -EINVAL,
                  "invalid power mode or flags");
        return finish(sd, result, -EINVAL);
    }

    {
        char detail[64];

        detail[0] = '\0';
        sd_append_str(detail, sizeof(detail), "request ");
        sd_append_str(detail, sizeof(detail), svc_power_mode_str(mode));
        phase_log(sd, ops, ctx, SVC_POWER_PHASE_REQUESTED, 0, detail);
    }

    /* FREEZE: no new service, driver or claim work from here on (B20). */
    sd->phase = SVC_POWER_PHASE_FREEZE;
    rc = ops->freeze ? ops->freeze(ctx) : 0;
    phase_log(sd, ops, ctx, SVC_POWER_PHASE_FREEZE, rc,
              rc < 0 ? "freeze failed" : "service management frozen");
    if (rc < 0)
    {
        abort_status = rc;
        goto abort;
    }

    /* SESSIONS_DOWN: reverse order, the chain-owned services stay up. */
    sd->phase = SVC_POWER_PHASE_SESSIONS_DOWN;
    {
        uint32_t stopped = 0;

        rc = ops->sessions_down ? ops->sessions_down(ctx, requester_pid,
                                                     &stopped) : 0;
        sd->stopped += stopped;
        {
            char detail[64];

            detail[0] = '\0';
            sd_append_str(detail, sizeof(detail), "stopped ");
            sd_append_u32(detail, sizeof(detail), stopped);
            sd_append_str(detail, sizeof(detail), " service(s)");
            phase_log(sd, ops, ctx, SVC_POWER_PHASE_SESSIONS_DOWN, rc, detail);
        }
    }

    /* SYNC: log storage detach first, then every volume. */
    sd->phase = SVC_POWER_PHASE_SYNC;
    rc = ops->log_detach ? ops->log_detach(ctx) : 0;
    if (rc < 0 && ops->log)
        ops->log(ctx, SVC_POWER_PHASE_SYNC, LOG_EVENT_SHUTDOWN_SYNC, rc,
                 "log storage detach failed; continuing");
    nvol = 0;
    rc = ops->fs_list ? ops->fs_list(ctx, ids, SHUTDOWN_MAX_VOLUMES, &nvol) : 0;
    if (rc < 0)
    {
        sync_error = 1;
        if (ops->log)
            ops->log(ctx, SVC_POWER_PHASE_SYNC, LOG_EVENT_SHUTDOWN_SYNC, rc,
                     "volume enumeration failed");
    }
    for (uint32_t i = 0; i < nvol; i++)
    {
        char detail[64];
        int32_t vrc = ops->fs_sync ? ops->fs_sync(ctx, ids[i]) : 0;

        detail[0] = '\0';
        sd_append_str(detail, sizeof(detail), "sync volume ");
        sd_append_u32(detail, sizeof(detail), ids[i]);
        if (vrc == 0)
        {
            sd->synced++;
            if (ops->log)
                ops->log(ctx, SVC_POWER_PHASE_SYNC, LOG_EVENT_SHUTDOWN_SYNC, 0, detail);
        }
        else
        {
            sync_error = 1;
            sd_append_str(detail, sizeof(detail), " failed ");
            sd_append_i32(detail, sizeof(detail), vrc);
            if (ops->log)
                ops->log(ctx, SVC_POWER_PHASE_SYNC, LOG_EVENT_SHUTDOWN_SYNC, vrc, detail);
        }
    }
    if (sync_error && !force)
    {
        phase_log(sd, ops, ctx, SVC_POWER_PHASE_SYNC, -EIO,
                  "sync failed; refusing power off (use --force)");
        abort_status = -EIO;
        goto abort;
    }
    sd->sync_done = 1;
    phase_log(sd, ops, ctx, SVC_POWER_PHASE_SYNC, sync_error ? -EIO : 0,
              sync_error ? "sync failed; forced" : "all volumes synced");

    if (budget_expired(sd, ops, ctx))
    {
        phase_log(sd, ops, ctx, SVC_POWER_PHASE_SYNC, -ETIMEDOUT,
                  "shutdown budget exceeded after sync; forcing power");
        if (mode == SVC_POWER_QUIESCE)
        {
            abort_status = -ETIMEDOUT;
            goto abort;
        }
    }

    /* UNMOUNT: EBUSY only warns, EIO refuses like a failed sync. */
    sd->phase = SVC_POWER_PHASE_UNMOUNT;
    for (uint32_t i = 0; i < nvol; i++)
    {
        uint32_t handles = 0;
        char detail[80];
        int32_t vrc = ops->fs_unmount ? ops->fs_unmount(ctx, ids[i], &handles)
                                      : 0;

        if (vrc == 0)
            continue;
        detail[0] = '\0';
        sd_append_str(detail, sizeof(detail), "unmount volume ");
        sd_append_u32(detail, sizeof(detail), ids[i]);
        if (vrc == -EBUSY)
        {
            sd_append_str(detail, sizeof(detail), " busy with ");
            sd_append_u32(detail, sizeof(detail), handles);
            sd_append_str(detail, sizeof(detail), " handle(s); continuing");
            if (ops->log)
                ops->log(ctx, SVC_POWER_PHASE_UNMOUNT, LOG_EVENT_SHUTDOWN_UNMOUNT, vrc, detail);
            continue;
        }
        sd_append_str(detail, sizeof(detail), " failed ");
        sd_append_i32(detail, sizeof(detail), vrc);
        if (ops->log)
            ops->log(ctx, SVC_POWER_PHASE_UNMOUNT, LOG_EVENT_SHUTDOWN_UNMOUNT, vrc, detail);
        if (vrc == -EIO && !force)
        {
            abort_status = -EIO;
            phase_log(sd, ops, ctx, SVC_POWER_PHASE_UNMOUNT, -EIO,
                      "unmount I/O error; refusing power off");
            goto abort;
        }
    }
    phase_log(sd, ops, ctx, SVC_POWER_PHASE_UNMOUNT, 0, "unmount phase done");

    /* STOP_FS: the filesystem server is gone after this. */
    sd->phase = SVC_POWER_PHASE_STOP_FS;
    rc = ops->svc_stop_wait ? ops->svc_stop_wait(ctx, "fs",
                                                SHUTDOWN_STOP_TIMEOUT_MS) : 0;
    if (rc == 0)
        sd->stopped++;
    phase_log(sd, ops, ctx, SVC_POWER_PHASE_STOP_FS, rc,
              rc < 0 ? "fs stop escalated" : "fs stopped");

    /* FLUSH_BLOCK: the driver release path flushes the hardware cache. */
    sd->phase = SVC_POWER_PHASE_FLUSH_BLOCK;
    rc = ops->block_flush ? ops->block_flush(ctx) : 0;
    phase_log(sd, ops, ctx, SVC_POWER_PHASE_FLUSH_BLOCK, rc,
              rc < 0 ? "block flush failed" : "block caches flushed");
    if (rc == -EIO && !force)
    {
        abort_status = -EIO;
        goto abort;
    }

    /* STOP_BLOCK. */
    sd->phase = SVC_POWER_PHASE_STOP_BLOCK;
    rc = ops->svc_stop_wait ? ops->svc_stop_wait(ctx, "block",
                                                SHUTDOWN_STOP_TIMEOUT_MS) : 0;
    if (rc == 0)
        sd->stopped++;
    phase_log(sd, ops, ctx, SVC_POWER_PHASE_STOP_BLOCK, rc,
              rc < 0 ? "block stop escalated" : "block stopped");

    /* UNBIND: every bound driver through drvmgr. */
    sd->phase = SVC_POWER_PHASE_UNBIND;
    {
        uint32_t unbound = 0;

        rc = ops->unbind ? ops->unbind(ctx, &unbound) : 0;
        sd->unbound = unbound;
        {
            char detail[64];

            detail[0] = '\0';
            sd_append_str(detail, sizeof(detail), "unbound ");
            sd_append_u32(detail, sizeof(detail), unbound);
            sd_append_str(detail, sizeof(detail), " driver(s)");
            if (rc < 0)
            {
                sd_append_str(detail, sizeof(detail), " (");
                sd_append_i32(detail, sizeof(detail), rc);
                sd_append_str(detail, sizeof(detail), ")");
            }
            phase_log(sd, ops, ctx, SVC_POWER_PHASE_UNBIND, rc, detail);
        }
    }

    /* DMA_VERIFY: quarantined devices are recorded, not fatal (B16). */
    sd->phase = SVC_POWER_PHASE_DMA_VERIFY;
    {
        uint32_t active = 0, quarantine = 0;

        rc = ops->dma_verify ? ops->dma_verify(ctx, &active, &quarantine) : 0;
        sd->quarantine = quarantine;
        {
            char detail[80];

            detail[0] = '\0';
            sd_append_str(detail, sizeof(detail), "active owners ");
            sd_append_u32(detail, sizeof(detail), active);
            sd_append_str(detail, sizeof(detail), ", quarantine ");
            sd_append_u32(detail, sizeof(detail), quarantine);
            phase_log(sd, ops, ctx, SVC_POWER_PHASE_DMA_VERIFY, rc, detail);
        }
    }

    if (mode == SVC_POWER_QUIESCE)
    {
        phase_log(sd, ops, ctx, SVC_POWER_PHASE_DMA_VERIFY, 0,
                  "quiesce complete");
        return finish(sd, result, 0);
    }

    /* FINAL_LOG: last record, then logd and the rest (console last). */
    sd->phase = SVC_POWER_PHASE_FINAL_LOG;
    rc = ops->final_log ? ops->final_log(ctx) : 0;
    phase_log(sd, ops, ctx, SVC_POWER_PHASE_FINAL_LOG, rc,
              rc < 0 ? "final log had errors" : "final record written");

    /* POWER_OFF / RESET: the only architecture-dependent step. */
    sd->phase = (mode == SVC_POWER_REBOOT) ? SVC_POWER_PHASE_RESET
                                           : SVC_POWER_PHASE_POWER_OFF;
    rc = ops->arch_power ? ops->arch_power(ctx, mode) : -ENODEV;
    phase_log(sd, ops, ctx, sd->phase, rc,
              rc < 0 ? "architecture power hook failed; system stays up"
                     : "architecture power hook accepted");
    if (rc < 0)
    {
        abort_status = rc;
        goto abort;
    }
    (void)finish(sd, result, 0);
    return 1; /* the power hook accepted the request */

abort:
    {
        char detail[64];

        detail[0] = '\0';
        sd_append_str(detail, sizeof(detail), "ABORT at ");
        sd_append_str(detail, sizeof(detail),
                      svc_power_phase_str(sd->last_phase));
        sd_append_str(detail, sizeof(detail), " status ");
        sd_append_i32(detail, sizeof(detail), abort_status);
        if (ops->log)
            ops->log(ctx, sd->last_phase, LOG_EVENT_SHUTDOWN_POWER, abort_status, detail);
    }
    if (ops->unfreeze)
        (void)ops->unfreeze(ctx);
    return finish(sd, result, abort_status);
}

/* ------------------------------------------------------------------ */
/* PID 1 integration                                                  */
/* ------------------------------------------------------------------ */

#ifndef SHUTDOWN_HOST_TEST

#include <device.h>
#include <drv_ipc.h>
#include <fcntl.h>
#include <fs_ipc.h>
#include <fsclient.h>
#include <ipc.h>
#include <log.h>
#include <log_client.h>
#include <signal.h>
#include <stdio.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <blockclient.h>

typedef struct init_sd_ctx
{
    svcmgr_t *mgr;
    const shutdown_hooks_t *hooks;
} init_sd_ctx_t;

static uint64_t sd_now_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0 || ts.tv_sec < 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000ULL +
           (uint64_t)((uint32_t)ts.tv_nsec / 1000000u);
}

static void sd_sleep_ms(uint32_t ms)
{
    struct timespec ts;

    ts.tv_sec = (long)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    (void)nanosleep(&ts, NULL);
}

static int svc_active(const svc_entry_t *e)
{
    return e->state == SVC_STATE_STARTING || e->state == SVC_STATE_READY ||
           e->state == SVC_STATE_STOPPING;
}

/* Services the shutdown chain owns itself: they stop in a fixed phase. */
static int chain_owned(const char *name)
{
    return strcmp(name, "fs") == 0 || strcmp(name, "block") == 0 ||
           strcmp(name, "drvmgr") == 0 || strcmp(name, "console") == 0 ||
           strcmp(name, "logd") == 0;
}

static int wait_service_down(init_sd_ctx_t *c, const char *name,
                             uint32_t timeout_ms)
{
    const uint64_t deadline = sd_now_ms() + timeout_ms;
    int idx;

    for (;;)
    {
        if (c->hooks->reap)
            (void)c->hooks->reap(c->hooks->ctx);
        svcmgr_step(c->mgr, sd_now_ms());

        idx = svcmgr_find(c->mgr, name);
        if (idx < 0)
            return 0;
        const svc_entry_t *e = &c->mgr->services[idx];
        if (!svc_active(e) && e->pid <= 0)
            return 0;
        if ((int64_t)(deadline - sd_now_ms()) <= 0)
            break;
        sd_sleep_ms(10);
    }

    /* Stop timeout: SIGKILL, then give the exit two more seconds (B14). */
    idx = svcmgr_find(c->mgr, name);
    if (idx >= 0 && c->mgr->services[idx].pid > 0)
        (void)kill(c->mgr->services[idx].pid, SIGKILL);
    {
        const uint64_t kill_deadline = sd_now_ms() + 2000;
        while ((int64_t)(kill_deadline - sd_now_ms()) > 0)
        {
            if (c->hooks->reap)
                (void)c->hooks->reap(c->hooks->ctx);
            svcmgr_step(c->mgr, sd_now_ms());
            idx = svcmgr_find(c->mgr, name);
            if (idx < 0 || (!svc_active(&c->mgr->services[idx]) &&
                            c->mgr->services[idx].pid <= 0))
                return 0;
            sd_sleep_ms(10);
        }
    }
    return -ETIMEDOUT;
}

static int op_freeze(void *ctx)
{
    init_sd_ctx_t *c = ctx;

    svcmgr_set_frozen(c->mgr, 1);
    return 0;
}

static int op_unfreeze(void *ctx)
{
    init_sd_ctx_t *c = ctx;

    svcmgr_set_frozen(c->mgr, 0);
    return 0;
}

static int op_sessions_down(void *ctx, uint32_t requester_pid,
                            uint32_t *stopped_out)
{
    init_sd_ctx_t *c = ctx;
    char names[SVC_MAX_SERVICES][SVC_NAME_MAX];
    uint32_t count = 0;
    uint32_t stopped = 0;

    if (stopped_out)
        *stopped_out = 0;

    /* Reverse profile order = reverse dependency order. */
    for (uint32_t n = c->mgr->count; n > 0; n--)
    {
        svc_entry_t *e = &c->mgr->services[n - 1];

        if (!svc_active(e) || e->pid <= 0)
            continue;
        if ((int32_t)requester_pid == e->pid || chain_owned(e->spec.name))
            continue;
        if (count >= SVC_MAX_SERVICES)
            break;
        strcpy(names[count++], e->spec.name);
    }

    for (uint32_t i = 0; i < count; i++)
    {
        const int idx = svcmgr_find(c->mgr, names[i]);
        if (idx < 0)
            continue;
        if (c->mgr->services[idx].pid > 0)
            (void)kill(c->mgr->services[idx].pid, SIGHUP);
        (void)svcmgr_cmd_stop(c->mgr, names[i], sd_now_ms());
    }
    for (uint32_t i = 0; i < count; i++)
    {
        if (wait_service_down(c, names[i], SHUTDOWN_STOP_TIMEOUT_MS) == 0)
            stopped++;
    }
    if (stopped_out)
        *stopped_out = stopped;
    return 0;
}

static int fs_service_index(init_sd_ctx_t *c)
{
    const int idx = svcmgr_find(c->mgr, "fs");

    if (idx < 0 || c->mgr->services[idx].state != SVC_STATE_READY ||
        c->mgr->services[idx].client_ep_fd < 0)
        return -1;
    return idx;
}

static int fs_client_open_here(init_sd_ctx_t *c, fs_client_t *client)
{
    const int idx = fs_service_index(c);

    /* No filesystem server: there is nothing to sync or unmount. */
    if (idx < 0)
        return -ENODEV;
    return fs_client_init(client, c->mgr->services[idx].client_ep_fd) < 0
               ? -EIO
               : 0;
}

static int op_fs_list(void *ctx, uint32_t *ids, uint32_t max,
                      uint32_t *count_out)
{
    init_sd_ctx_t *c = ctx;
    fs_client_t client;
    int rc;

    if (count_out)
        *count_out = 0;
    rc = fs_client_open_here(c, &client);
    if (rc == -ENODEV)
        return 0;
    if (rc < 0)
        return rc;
    rc = fs_client_list_volumes(&client, ids, max, count_out);
    fs_client_destroy(&client);
    return rc < 0 ? -(errno ? errno : EIO) : 0;
}

static int op_fs_sync(void *ctx, uint32_t volume_id)
{
    init_sd_ctx_t *c = ctx;
    fs_client_t client;
    int rc;

    rc = fs_client_open_here(c, &client);
    if (rc < 0)
        return rc;
    rc = fs_client_sync_volume(&client, volume_id);
    fs_client_destroy(&client);
    return rc < 0 ? -(errno ? errno : EIO) : 0;
}

static int op_fs_unmount(void *ctx, uint32_t volume_id, uint32_t *handles_out)
{
    init_sd_ctx_t *c = ctx;
    fs_client_t client;
    int rc;

    if (handles_out)
        *handles_out = 0;
    rc = fs_client_open_here(c, &client);
    if (rc < 0)
        return rc;
    rc = fs_client_unmount(&client, volume_id, handles_out);
    if (rc < 0)
        rc = -(errno ? errno : EIO);
    fs_client_destroy(&client);
    return rc;
}

static int op_svc_stop_wait(void *ctx, const char *name, uint32_t timeout_ms)
{
    init_sd_ctx_t *c = ctx;
    const int idx = svcmgr_find(c->mgr, name);

    if (idx < 0 || !svc_active(&c->mgr->services[idx]))
        return 0;
    (void)svcmgr_cmd_stop(c->mgr, name, sd_now_ms());
    return wait_service_down(c, name, timeout_ms);
}

static int name_is_block(const char *name)
{
    static const char prefix[] = "block";

    for (size_t i = 0; prefix[i]; i++)
        if (!name || name[i] != prefix[i])
            return 0;
    return 1;
}

static int op_block_flush(void *ctx)
{
    init_sd_ctx_t *c = ctx;
    int32_t first_error = 0;
    uint32_t flushed = 0;

    for (uint32_t i = 0; i < c->mgr->count; i++)
    {
        svc_entry_t *e = &c->mgr->services[i];
        block_client_t bc;

        if (e->state != SVC_STATE_READY || e->client_ep_fd < 0)
            continue;
        if (!name_is_block(e->spec.publish_name))
            continue;
        if (block_client_init(&bc, e->client_ep_fd) < 0)
        {
            if (!first_error)
                first_error = -(errno ? errno : EIO);
            continue;
        }
        const int rc = block_client_flush(&bc);
        block_client_close(&bc);
        if (rc < 0 && !first_error)
            first_error = -(errno ? errno : EIO);
        else if (rc == 0)
            flushed++;
    }
    return first_error;
}

static int op_unbind(void *ctx, uint32_t *count_out)
{
    init_sd_ctx_t *c = ctx;
    const int idx = svcmgr_find(c->mgr, "drvmgr");
    int shm = -1;
    void *win = MAP_FAILED;
    uint32_t unbound = 0;
    int rc = 0;

    if (count_out)
        *count_out = 0;
    if (idx < 0 || c->mgr->services[idx].state != SVC_STATE_READY ||
        c->mgr->services[idx].client_ep_fd < 0)
        return -ENODEV;

    /*
     * init owns every driver instance it spawned.  Stop them through their
     * own stop channels first (SIGKILL as the last resort) and reap them,
     * so drvmgr's unbind path never has to call back into the init process
     * that is currently blocked waiting for drvmgr's reply.
     */
    if (c->hooks->force_stop_drivers)
        c->hooks->force_stop_drivers(c->hooks->ctx);

    shm = shm_create(DRV_LIST_BUF_SZ);
    if (shm < 0)
        return -ENOMEM;
    win = mmap(0, DRV_LIST_BUF_SZ, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (win == MAP_FAILED || munmap(win, DRV_LIST_BUF_SZ) < 0 ||
        shm_map(shm, win, SHM_WRITABLE) < 0)
    {
        if (win != MAP_FAILED)
            (void)munmap(win, DRV_LIST_BUF_SZ);
        close(shm);
        return -ENOMEM;
    }

    mupix_ipc_msg_t msg;
    ipc_msg_init(&msg, DRV_IPC_PROTO);
    msg.words[0] = (uint64_t)DRV_OP_LIST_BINDINGS |
                   ((uint64_t)DRV_MAX_BINDINGS << 32);
    msg.cap_fd = shm;
    msg.cap_rights = ACCESS_READ | ACCESS_WRITE;
    msg.deadline_ns = 3000ULL * 1000000ULL;

    if (ipc_call_v2(c->mgr->services[idx].client_ep_fd, &msg) < 0 ||
        (int64_t)msg.words[0] < 0)
    {
        (void)shm_unmap(win);
        close(shm);
        return -EIO;
    }

    const uint32_t count = (uint32_t)msg.words[1];
    const mupix_drv_binding_info_t *rows =
        (const mupix_drv_binding_info_t *)win;
    for (uint32_t i = 0; i < count && i < DRV_MAX_BINDINGS; i++)
    {
        if (rows[i].bind_state != DRV_BIND_BOUND &&
            rows[i].bind_state != DRV_BIND_BINDING &&
            rows[i].bind_state != DRV_BIND_FAILED)
            continue;

        mupix_ipc_msg_t u;
        ipc_msg_init(&u, DRV_IPC_PROTO);
        u.words[0] = (uint64_t)DRV_OP_UNBIND |
                     ((uint64_t)rows[i].dev_id << 32);
        u.deadline_ns = 3000ULL * 1000000ULL;
        if (ipc_call_v2(c->mgr->services[idx].client_ep_fd, &u) < 0)
        {
            if (!rc)
                rc = -EIO;
            continue;
        }
        if ((int64_t)u.words[0] == 0)
            unbound++;
        else if (!rc)
            rc = (int32_t)u.words[0];
    }

    (void)shm_unmap(win);
    close(shm);
    if (count_out)
        *count_out = unbound;
    return rc;
}

static int op_dma_verify(void *ctx, uint32_t *active_out,
                         uint32_t *quarantine_out)
{
    static mupix_device_info_t devices[DEVICE_MAX];
    const uint64_t deadline = sd_now_ms() + SHUTDOWN_DMA_TIMEOUT_MS;

    (void)ctx;
    if (active_out)
        *active_out = 0;
    if (quarantine_out)
        *quarantine_out = 0;

    for (;;)
    {
        uint64_t seq = 0;
        uint32_t active = 0, quarantine = 0;
        const int n = device_list(devices, DEVICE_MAX, &seq);

        for (int i = 0; i < n; i++)
        {
            const mupix_device_info_t *d = &devices[i];

            if (d->state == DEVICE_STATE_QUARANTINED)
                quarantine++;
            else if (d->owner_kind == DEVICE_OWNER_USER && d->owner_pid > 0)
                active++;
        }
        if (active_out)
            *active_out = active;
        if (quarantine_out)
            *quarantine_out = quarantine;
        if (active == 0 || (int64_t)(deadline - sd_now_ms()) <= 0)
            return active == 0 ? 0 : -EBUSY;
        sd_sleep_ms(10);
    }
}

static int op_final_log(void *ctx)
{
    init_sd_ctx_t *c = ctx;
    int rc = 0;
    char names[SVC_MAX_SERVICES][SVC_NAME_MAX];
    uint32_t count = 0;

    for (uint32_t n = c->mgr->count; n > 0; n--)
    {
        svc_entry_t *e = &c->mgr->services[n - 1];

        if (!svc_active(e) || e->pid <= 0)
            continue;
        if (strcmp(e->spec.name, "console") == 0)
            continue; /* console is always last */
        if (count < SVC_MAX_SERVICES)
            strcpy(names[count++], e->spec.name);
    }
    for (uint32_t i = 0; i < count; i++)
    {
        if (op_svc_stop_wait(c, names[i], SHUTDOWN_FINAL_TIMEOUT_MS) < 0)
            rc = -ETIMEDOUT;
    }
    if (op_svc_stop_wait(c, "console", SHUTDOWN_FINAL_TIMEOUT_MS) < 0)
        rc = -ETIMEDOUT;
    return rc;
}

static int op_arch_power(void *ctx, uint32_t mode)
{
    int rc;

    (void)ctx;
    rc = (mode == SVC_POWER_REBOOT) ? reboot() : shutdown();
    /*
     * Success does not return: the kernel parks or the machine goes away.
     * The raw syscall result is a negative errno, never -1 + errno.
     */
    return rc < 0 ? rc : -ENODEV;
}

static uint64_t op_now_ms(void *ctx)
{
    (void)ctx;
    return sd_now_ms();
}

static int op_log_detach(void *ctx)
{
    init_sd_ctx_t *c = ctx;

    return c->hooks->log_detach ? c->hooks->log_detach(c->hooks->ctx) : 0;
}

static void op_log(void *ctx, uint32_t phase, uint16_t event_id,
                   int32_t status, const char *detail)
{
    init_sd_ctx_t *c = ctx;

    if (c->hooks->log)
        c->hooks->log(c->hooks->ctx, phase, event_id, status, detail);
}

int init_shutdown_run(svcmgr_t *mgr, const shutdown_hooks_t *hooks,
                      uint32_t mode, uint32_t flags, uint32_t requester_pid,
                      shutdown_result_t *result)
{
    const shutdown_ops_t ops = {
        .log           = op_log,
        .now_ms        = op_now_ms,
        .freeze        = op_freeze,
        .unfreeze      = op_unfreeze,
        .sessions_down = op_sessions_down,
        .log_detach    = op_log_detach,
        .fs_list       = op_fs_list,
        .fs_sync       = op_fs_sync,
        .fs_unmount    = op_fs_unmount,
        .svc_stop_wait = op_svc_stop_wait,
        .block_flush   = op_block_flush,
        .unbind        = op_unbind,
        .dma_verify    = op_dma_verify,
        .final_log     = op_final_log,
        .arch_power    = op_arch_power,
    };
    init_sd_ctx_t c;
    shutdown_t sd;

    if (!mgr || !hooks)
        return -EINVAL;
    c.mgr = mgr;
    c.hooks = hooks;
    return shutdown_run(&sd, &ops, &c, mode, flags, requester_pid, result);
}

#endif /* SHUTDOWN_HOST_TEST */
