// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/init/shutdown.h - PID 1 shutdown coordinator (plan 0.10-03 §3.8).
 *
 * The coordinator is a synchronous phase state machine owned by init:
 *
 *   REQUESTED -> FREEZE -> SESSIONS_DOWN -> SYNC -> UNMOUNT -> STOP_FS
 *     -> FLUSH_BLOCK -> STOP_BLOCK -> UNBIND -> DMA_VERIFY -> FINAL_LOG
 *     -> POWER_OFF | RESET
 *
 * Every phase goes through a shutdown_ops_t callback, so the exact order
 * and the error policy run unchanged in PID 1 and in tests/test_shutdown.c.
 * Sync always precedes every service stop; a failed sync or block flush
 * aborts the power off unless the caller explicitly forced it.
 */
#ifndef MUPIX_SHUTDOWN_H
#define MUPIX_SHUTDOWN_H

#include <stddef.h>
#include <stdint.h>

#include <svc_ipc.h>

#include "svcmgr.h"

/* Total shutdown budget; over it, a completed sync forces S5. */
#define SHUTDOWN_BUDGET_MS 60000u

/* Per-phase stop timeout when the profile does not override it. */
#define SHUTDOWN_STOP_TIMEOUT_MS 5000u
#define SHUTDOWN_SYNC_TIMEOUT_MS 10000u
#define SHUTDOWN_UNMOUNT_TIMEOUT_MS 5000u
#define SHUTDOWN_FLUSH_TIMEOUT_MS 5000u
#define SHUTDOWN_UNBIND_TIMEOUT_MS 10000u
#define SHUTDOWN_DMA_TIMEOUT_MS 2000u
#define SHUTDOWN_FINAL_TIMEOUT_MS 2000u

/* Longest volume list the coordinator keeps (the server caps at 8). */
#define SHUTDOWN_MAX_VOLUMES 16u

typedef struct shutdown_ops
{
    /*
     * Structured record for one phase: @phase is SVC_POWER_PHASE_*,
     * @event_id a LOG_EVENT_SHUTDOWN_* value, @status 0 or a negative
     * errno, @detail free text.
     */
    void (*log)(void *ctx, uint32_t phase, uint16_t event_id, int32_t status,
                const char *detail);

    /* Monotonic milliseconds (the budget is measured with it). */
    uint64_t (*now_ms)(void *ctx);

    /* Stop accepting starts/restarts/claims (plan B20).  */
    int (*freeze)(void *ctx);

    /* Return to the running policy after an aborted request (optional). */
    int (*unfreeze)(void *ctx);

    /*
     * Bring sessions and client services down (reverse dependency order,
     * except the shutdown-owned services and @requester_pid).  Counts the
     * services it stopped in @stopped_out; never aborts the shutdown.
     */
    int (*sessions_down)(void *ctx, uint32_t requester_pid,
                         uint32_t *stopped_out);

    /* Detach logd from its storage (fsync + close) before the sync. */
    int (*log_detach)(void *ctx);

    /* Enumerate every open filesystem volume. */
    int (*fs_list)(void *ctx, uint32_t *ids, uint32_t max, uint32_t *count_out);

    /* Flush one volume (block flush acknowledgement included). */
    int (*fs_sync)(void *ctx, uint32_t volume_id);

    /* Detach one volume; -EBUSY reports the open handle count. */
    int (*fs_unmount)(void *ctx, uint32_t volume_id, uint32_t *handles_out);

    /* Stop one service and wait for it (SIGTERM, then SIGKILL). */
    int (*svc_stop_wait)(void *ctx, const char *name, uint32_t timeout_ms);

    /* Flush every block service write cache. */
    int (*block_flush)(void *ctx);

    /* Unbind every bound driver through drvmgr; counts them. */
    int (*unbind)(void *ctx, uint32_t *count_out);

    /* Report active user DMA owners and quarantined devices. */
    int (*dma_verify)(void *ctx, uint32_t *active_out,
                      uint32_t *quarantine_out);

    /* Last record before power: logd and remaining services (console last). */
    int (*final_log)(void *ctx);

    /* Last step: power off or reset.  Does not return on success. */
    int (*arch_power)(void *ctx, uint32_t mode);
} shutdown_ops_t;

typedef struct shutdown_result
{
    int32_t  status;           /* 0 or the aborting negative errno */
    uint32_t last_phase;       /* SVC_POWER_PHASE_* reached or failed */
    uint32_t stopped_services;
    uint32_t unbound_drivers;
    uint32_t synced_volumes;
    uint32_t quarantine_devices;
} shutdown_result_t;

typedef struct shutdown
{
    uint32_t mode;           /* SVC_POWER_* */
    uint32_t flags;          /* SVC_POWER_F_* */
    uint32_t requester_pid;
    uint32_t phase;          /* current phase */
    uint32_t last_phase;     /* last completed/failed phase */
    uint32_t stopped;
    uint32_t unbound;
    uint32_t synced;
    uint32_t quarantine;
    uint64_t started_ms;
    uint8_t  sync_done;      /* the sync phase ran to its end */
    uint8_t  active;
} shutdown_t;

/* 1 when the (mode, flags) pair is a valid SVC_OP_POWER request. */
int shutdown_request_valid(uint32_t mode, uint32_t flags);

/*
 * Run the whole chain synchronously.
 *
 * Returns 0 when a quiesce request finished (result filled), 1 when the
 * power request was handed to the architecture hook (which did not
 * return in a real system), or a negative errno when the chain aborted and
 * the system stays up (result->last_phase names the failed phase).
 */
int shutdown_run(shutdown_t *sd, const shutdown_ops_t *ops, void *ctx,
                  uint32_t mode, uint32_t flags, uint32_t requester_pid,
                  shutdown_result_t *result);

/*
 * PID 1 entry point: builds the real ops (svcmgr, fssrv, blksrv, drvmgr,
 * device_list, power syscalls) and runs the chain.
 *
 * @reap is init's normal child reaper (waitpid + driver table + svcmgr);
 * @force_stop_drivers stops every supervised driver instance through its
 * stop channel (SIGKILL as the last resort) and is called before the
 * drvmgr unbind so drvmgr never has to call back into a busy init.
 * Returns like shutdown_run().
 */
typedef struct shutdown_hooks
{
    int (*reap)(void *ctx);
    void (*force_stop_drivers)(void *ctx);
    int (*log_detach)(void *ctx);
    void (*log)(void *ctx, uint32_t phase, uint16_t event_id, int32_t status,
                const char *detail);
    void *ctx;
} shutdown_hooks_t;

int init_shutdown_run(svcmgr_t *mgr, const shutdown_hooks_t *hooks,
                      uint32_t mode, uint32_t flags, uint32_t requester_pid,
                      shutdown_result_t *result);

#endif /* MUPIX_SHUTDOWN_H */
