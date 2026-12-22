// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef MUPIX_DRVMGR_CORE_H
#define MUPIX_DRVMGR_CORE_H

#include <stddef.h>
#include <stdint.h>

#include <device.h>
#include <drv_ipc.h>
#include <svc_ipc.h>

/*
 * Pure portable Driver Manager core (MUPIX 0.7-D).
 *
 * Implements:
 *   - Declarative driver manifest parser (/drivers.conf)
 *   - Deterministic device-to-driver candidate matching:
 *       exact-id (vendor+device) > vendor+class > class/mask > kind,
 *       tie-broken by manifest priority; remaining ties leave the device
 *       UNBOUND (DRV_BIND_AMBIGUOUS).
 *   - Monotonic device event stream consumption with automatic -ERANGE
 *     full-snapshot resynchronization.
 *   - Exclusive kernel device_claim() + PID 1 driver spawn + partial-init
 *     rollback + generation-checked DRV_OP_BIND_REPORT + bounded restarts.
 *
 * All OS syscalls and IPC calls are injected via drvmgr_ops_t so the exact
 * same code runs in user/drvmgr and in host tests (tests/test_drvmgr.c).
 */

#define DRV_MAX_RESTART_HISTORY    8u
#define DRV_DEFAULT_PRIORITY     100u
#define DRV_DEFAULT_BIND_TIMEOUT 3000u
#define DRV_DEFAULT_STOP_TIMEOUT 1000u
#define DRV_DEFAULT_MAX_RESTARTS    3u
#define DRV_DEFAULT_WINDOW_MS   10000u
#define DRV_DEFAULT_BACKOFF_MS    200u
#define DRV_MAX_BACKOFF_MS       5000u

typedef struct drv_manifest
{
    char     name[DRV_NAME_MAX];
    char     exec_path[DRV_EXEC_MAX];
    char     iface[DRV_IFACE_MAX];
    uint32_t bus_type;    /* DRV_BUS_ANY or DEVICE_BUS_* */
    uint32_t transport;   /* DRV_TRANSPORT_* */
    uint32_t kind;        /* DEVICE_KIND_* (when DRV_MANIFEST_HAS_KIND) */
    uint32_t vendor_id;
    uint32_t device_id;
    uint32_t class_code;
    uint32_t class_mask;
    uint32_t priority;
    uint32_t sdk_min;
    uint32_t sdk_max;
    uint32_t flags;       /* DRV_MANIFEST_* */
    uint32_t bind_timeout_ms;
    uint32_t max_restarts;
    uint32_t window_ms;
    uint32_t backoff_ms;
} drv_manifest_t;

typedef struct drv_match_result
{
    int32_t          manifest_idx;    /* winning index >= 0, or -1 */
    drv_match_tier_t tier;            /* winning specificity tier */
    uint32_t         candidate_count; /* matching enabled candidates */
    uint32_t         top_tie_count;   /* candidates tied at top (tier, priority) */
    drv_error_t      error;           /* DRV_ERR_NONE / NO_MATCH / AMBIGUOUS / SDK_MISMATCH */
} drv_match_result_t;

typedef struct drv_binding
{
    uint8_t             in_use;
    mupix_device_info_t dev;
    drv_bind_state_t    bind_state;
    drv_match_tier_t    match_tier;
    drv_error_t         last_error;
    int32_t             manifest_idx;
    int32_t             driver_pid;
    uint32_t            owner_gen;
    uint32_t            candidate_count;
    uint32_t            restarts;
    uint32_t            flags; /* DRV_BIND_FLAG_* */

    uint8_t             stopping;
    uint8_t             term_sent;
    uint8_t             kill_sent;
    uint64_t            bind_start_ms;
    uint64_t            backoff_until_ms;
    uint64_t            stop_start_ms;

    uint64_t            restart_hist[DRV_MAX_RESTART_HISTORY];
    uint32_t            restart_hist_count;
} drv_binding_t;

typedef struct drvmgr_ops
{
    /* Snapshot active kernel devices and current event seq. Returns count or -errno. */
    int (*device_list)(void *ctx, mupix_device_info_t *buf, uint32_t max,
                       uint64_t *seq_out);

    /*
     * Poll next device event after *after_seq_inout.
     * Returns 0 (event filled, *after_seq_inout updated), -EAGAIN (up to date),
     * or -ERANGE (ring overflow; caller must resync via device_list).
     */
    int (*poll_event)(void *ctx, uint64_t *after_seq_inout,
                      mupix_device_event_t *ev_out);

    /*
     * Exclusively claim (dev_id, expected_gen).
     * Returns claim capability fd >= 0 (and *owner_gen_out), or -EBUSY / -ENODEV / -errno.
     */
    int (*device_claim)(void *ctx, uint32_t dev_id, uint32_t expected_gen,
                        uint32_t access, uint32_t *owner_gen_out);

    /* Revoke an active claim capability fd (rollback path on spawn failure). */
    int (*device_release)(void *ctx, int claim_fd);

    /* Close a local fd (after passing claim_fd to PID 1 or after release). */
    void (*close_fd)(void *ctx, int fd);

    /*
     * Ask PID 1 to spawn @drv for @dev with @claim_fd and @owner_gen.
     * On success sets *out_pid (> 0) and returns 0; on failure returns -errno.
     */
    int (*spawn_driver)(void *ctx, const drv_manifest_t *drv,
                        const mupix_device_info_t *dev, int claim_fd,
                        uint32_t owner_gen, int *out_pid);

    /* Signal a PID 1-owned driver process (force=0 SIGTERM, force=1 SIGKILL). */
    int (*stop_driver)(void *ctx, int pid, int force);

    /*
     * Poll a PID 1-owned driver process state:
     * returns SVC_DRV_STATE_RUNNING (1), SVC_DRV_STATE_EXITED (2), or UNKNOWN (0).
     */
    int (*poll_driver_pid)(void *ctx, int pid, int *out_exit_status);

    /*
     * Optional: snapshot live PID 1-supervised driver instances so a restarted
     * drvmgr can adopt them as BOUND instead of losing them as EXTERNAL.
     * Returns count >= 0, or -errno on error.
     */
    int (*list_drivers)(void *ctx, mupix_svc_drv_info_t *buf, uint32_t max);

    /* Optional diagnostic log callback. */
    void (*log)(void *ctx, const char *msg);

    /* Optional structured audit callback (plan 00 L12): device claim,
     * release, quarantine and driver crash/restart events. */
    void (*audit)(void *ctx, uint16_t event_id, int32_t error,
                  const char *msg);
} drvmgr_ops_t;

typedef struct drvmgr
{
    drv_manifest_t      manifests[DRV_MAX_MANIFESTS];
    uint32_t            manifest_count;
    uint32_t            host_sdk_version;

    drv_binding_t       bindings[DRV_MAX_BINDINGS];
    uint64_t            last_seq;
    uint8_t             synced;
    uint8_t             need_resync;

    uint32_t            full_resyncs;
    uint32_t            events_processed;
    uint32_t            claim_conflicts;

    const drvmgr_ops_t *ops;
    void               *ops_ctx;
} drvmgr_t;

/* Initialize manager state with host SDK version and OS vtable. */
void drvmgr_init(drvmgr_t *mgr, uint32_t host_sdk_version,
                 const drvmgr_ops_t *ops, void *ops_ctx);

/* Populate a manifest with sane defaults. */
void drvmgr_manifest_defaults(drv_manifest_t *m);

/* Add a single validated manifest. Returns index >= 0 or -1 on error/duplicate. */
int drvmgr_add_manifest(drvmgr_t *mgr, const drv_manifest_t *m);

/*
 * Parse declarative [driver] blocks from @text.
 * Invalid individual blocks are skipped without poisoning valid entries.
 * Returns number of valid manifests added (>= 0), or -1 on invalid args.
 */
int drvmgr_parse_manifests(drvmgr_t *mgr, const char *text, size_t len);

/*
 * Evaluate all enabled manifests against @dev under DRIVER_MODEL rules:
 *   exact-id > vendor+class > class/mask > kind; tie-broken by priority;
 *   remaining tie returns manifest_idx = -1, error = DRV_ERR_AMBIGUOUS.
 */
void drvmgr_select_driver(const drvmgr_t *mgr, const mupix_device_info_t *dev,
                          drv_match_result_t *out);

/* Perform initial snapshot sync via ops->device_list (also used on resync). */
int drvmgr_resync(drvmgr_t *mgr, uint64_t now_ms);

/*
 * Advance event polling, -ERANGE resync, driver liveness/timeout checks,
 * stop escalations, backoff timers, and matching/claiming of unbound devices.
 */
void drvmgr_step(drvmgr_t *mgr, uint64_t now_ms);

/*
 * Handle a driver instance's DRV_OP_BIND_REPORT notification.
 * Validates the IPC peer PID and (dev_id, dev_gen, owner_gen) against the BINDING slot.
 * @status == 0 marks DRV_BIND_BOUND; negative triggers rollback/backoff.
 * Returns 0 on accept, -EACCES for a different driver, -EINVAL for stale state.
 */
int drvmgr_handle_bind_report(drvmgr_t *mgr, uint32_t dev_id, uint32_t dev_gen,
                              uint32_t owner_gen, int caller_pid, int status,
                              uint64_t now_ms);

/* Administrative commands exposed via /services/drvmgr. */
int drvmgr_cmd_unbind(drvmgr_t *mgr, uint32_t dev_id, uint64_t now_ms);
int drvmgr_cmd_rebind(drvmgr_t *mgr, uint32_t dev_id, uint64_t now_ms);

/* Snapshot helpers for DRV_OP_LIST_DRIVERS and DRV_OP_LIST_BINDINGS. */
uint32_t drvmgr_snapshot_manifests(const drvmgr_t *mgr,
                                   mupix_drv_manifest_info_t *out,
                                   uint32_t max);
uint32_t drvmgr_snapshot_bindings(const drvmgr_t *mgr,
                                  mupix_drv_binding_info_t *out,
                                  uint32_t max);

/* Count currently tracked devices and BOUND devices. */
void drvmgr_counts(const drvmgr_t *mgr, uint32_t *out_tracked,
                   uint32_t *out_bound);

#endif /* MUPIX_DRVMGR_CORE_H */
