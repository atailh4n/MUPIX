// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef MUPIX_SVCMGR_H
#define MUPIX_SVCMGR_H

#include <stddef.h>
#include <stdint.h>

#include <svc_ipc.h>

/*
 * Pure portable Service Manager core (MUPIX 0.7-B).
 *
 * Manages service profiles, dependency validation (missing deps & cycles),
 * 5-stage service lifecycle (WAITING -> STARTING -> READY -> STOPPING ->
 * STOPPED/BACKOFF/FAILED), generation-tagged readiness handshakes, reverse-
 * order shutdown, crash propagation to dependents, bounded restart budgets
 * with observation windows, and isolated session lifecycles.
 *
 * OS interactions (fork/exec, pipes, publish/unpublish, kill, logging) are
 * injected via svcmgr_ops_t so the exact same implementation runs in PID 1
 * (user/init) and in the host test suite (tests/test_svcmgr.c).
 */

#define SVC_MAX_SERVICES        16u
#define SVC_MAX_DEPS             4u
#define SVC_MAX_RESTART_HISTORY  8u
#define SVC_PATH_MAX            48u
#define SVC_ARGS_MAX           128u
#define SVC_ARGV_CAP            16u /* includes trailing NULL */

#define SVC_DEFAULT_READY_TIMEOUT_MS 5000u
#define SVC_DEFAULT_STOP_TIMEOUT_MS  1000u
#define SVC_DEFAULT_WINDOW_MS       10000u
#define SVC_DEFAULT_BACKOFF_MS        200u
#define SVC_MAX_BACKOFF_MS           5000u
#define SVC_DEFAULT_MAX_RESTARTS        3u

typedef enum svc_proto
{
    SVC_PROTO_PIPE_READY = 0, /* legacy: <ep> <ready_fd>, writes 'R' */
    SVC_PROTO_CONSOLE    = 1, /* consrv: <out_ep> <in_ep>, ready on exec */
    SVC_PROTO_IPC_V2     = 2, /* IPC v2: <ep> <ctl_ep> <id> <gen>, SVC_OP_READY */
    SVC_PROTO_SESSION    = 3  /* interactive session (shell/dispsrv) */
} svc_proto_t;

typedef enum svc_restart_policy
{
    SVC_RESTART_NEVER      = 0,
    SVC_RESTART_ON_FAILURE = 1,
    SVC_RESTART_ALWAYS     = 2
} svc_restart_policy_t;

typedef struct svc_spec
{
    char name[SVC_NAME_MAX];
    char exec_path[SVC_PATH_MAX];
    char publish_name[SVC_PUB_MAX];
    char args[SVC_ARGS_MAX];
    char deps[SVC_MAX_DEPS][SVC_NAME_MAX];
    uint32_t dep_count;
    svc_proto_t proto;
    uint32_t proto_version;
    svc_restart_policy_t restart;
    uint32_t max_restarts;
    uint32_t window_ms;
    uint32_t backoff_ms;
    uint32_t ready_timeout_ms;
    uint32_t stop_timeout_ms;
    uint8_t optional;
    uint8_t is_session;
} svc_spec_t;

typedef struct svc_entry
{
    uint32_t id;
    svc_spec_t spec;

    /* Resolved dependency graph indices (-1 if unresolved). */
    int32_t dep_idx[SVC_MAX_DEPS];
    uint32_t dep_gen[SVC_MAX_DEPS];

    /* Runtime lifecycle state. */
    svc_state_t state;
    svc_error_t last_error;
    int32_t pid;
    uint32_t generation;
    uint32_t restarts;
    uint8_t ever_ready;
    uint8_t published;
    uint32_t registration; /* registry generation, separate from restart count */

    /* Stop / restart coordination flags. */
    uint8_t want_restart;
    uint8_t restart_on_dep;
    uint8_t term_sent;
    uint8_t kill_sent;

    /* Monotonic timestamps in milliseconds. */
    uint64_t start_ms;
    uint64_t ready_ms;
    uint64_t stop_start_ms;
    uint64_t backoff_until_ms;

    /* Sliding window of recent restart timestamps. */
    uint64_t restart_hist[SVC_MAX_RESTART_HISTORY];
    uint32_t restart_hist_count;

    /* OS-owned supervisor handles (opaque to svcmgr core; cleaned via ops). */
    int client_ep_fd;
    int aux_ep_fd;     /* console input endpoint */
    int ready_pipe_fd;
} svc_entry_t;

typedef struct svcmgr_ops
{
    /*
     * Spawn @svc at its current @svc->generation.
     * On success sets @svc->pid (> 0) and any supervisor FDs, returns 0.
     * On exec/binary failure returns -SVC_ERR_EXEC (or other negative code).
     */
    int (*spawn)(void *ctx, svc_entry_t *svc, uint64_t now_ms);

    /*
     * Poll non-blocking readiness pipe for SVC_PROTO_PIPE_READY.
     * Returns: 1 = ready, 0 = pending, -1 = failed/EOF.
     */
    int (*poll_ready)(void *ctx, svc_entry_t *svc);

    /* Publish /services/<publish_name> for @svc. Returns 0 or -errno. */
    int (*publish)(void *ctx, svc_entry_t *svc);

    /* Unpublish /services/<publish_name> if published. */
    void (*unpublish)(void *ctx, svc_entry_t *svc);

    /* Send signal @sig (15 = SIGTERM, 9 = SIGKILL) to @pid. */
    int (*signal)(void *ctx, int pid, int sig);

    /* Close and reset all supervisor FDs owned by @svc. */
    void (*cleanup_fds)(void *ctx, svc_entry_t *svc);

    /* Optional diagnostic log hook. */
    void (*log)(void *ctx, const char *msg);

    /*
     * Optional structured audit hook (plan 00 L12): called for service
     * crashes and restarts.  @event_id is a LOG_EVENT_* value, @error a
     * negative errno or 0, @detail a short human-readable description.
     */
    void (*audit)(void *ctx, const char *name, uint32_t generation,
                  uint16_t event_id, int32_t error, const char *detail);
} svcmgr_ops_t;

typedef struct svcmgr
{
    svc_entry_t services[SVC_MAX_SERVICES];
    uint32_t count;
    uint8_t validated;
    uint8_t boot_settled;
    /*
     * Shutdown freeze (plan 0.10-03 §3.8): once set, no service is started
     * or restarted and START/RESTART requests are refused.  STOP continues
     * to work, which is all the shutdown chain needs.
     */
    uint8_t frozen;
    /*
     * First-service lead gate (plan 0.10-03 B10): the head of the profile
     * is started alone and the rest wait until it settles once (READY, or
     * any failure state) or its ready timeout expires.  logd is promoted to
     * the head by init so every later service's records are captured, and
     * the gate is one-shot: a later logd crash never stops the boot.
     */
    uint8_t lead_settled;
    uint8_t lead_deadline_set;
    uint64_t lead_deadline_ms;
    const svcmgr_ops_t *ops;
    void *ops_ctx;
} svcmgr_t;

/* Initialize manager state with OS operation hooks. */
void svcmgr_init(svcmgr_t *mgr, const svcmgr_ops_t *ops, void *ops_ctx);

/* Populate a svc_spec_t with sane defaults. */
void svcmgr_spec_defaults(svc_spec_t *spec);

/* Register one service record. Returns index >= 0 or -1 on error/duplicate. */
int svcmgr_add(svcmgr_t *mgr, const svc_spec_t *spec);

/*
 * Parse a declarative [service] profile text into @mgr.
 * Returns number of services added (>= 0), or -1 on syntax/overflow error.
 */
int svcmgr_parse_profile(svcmgr_t *mgr, const char *text, size_t len);

/*
 * Validate dependency references and detect cycles.
 * Offending chains are marked SVC_STATE_INVALID and logged; valid services
 * remain SVC_STATE_WAITING.  Returns number of invalid services (0 = clean).
 */
int svcmgr_validate(svcmgr_t *mgr);

/* Look up a service index by name, or -1 if not found. */
int svcmgr_find(const svcmgr_t *mgr, const char *name);

/*
 * Advance all timers, readiness polls, reverse-order stop escalations,
 * backoff expirations, and eligible service starts at monotonic time @now_ms.
 */
void svcmgr_step(svcmgr_t *mgr, uint64_t now_ms);

/*
 * Handle an IPC v2 SVC_OP_READY notification from a starting service.
 * Strictly checks service id, STARTING state, generation and proto_version.
 * Returns 0 on accept or -1 on stale/invalid notification.
 */
int svcmgr_handle_ready(svcmgr_t *mgr, uint32_t svc_id, uint32_t generation,
                        uint32_t proto_version, uint64_t now_ms);

/*
 * Notify the manager that child @pid exited with @exit_status at @now_ms.
 * Cleans up FDs, propagates dependency failures to dependents, and schedules
 * bounded restarts if allowed by policy.
 */
void svcmgr_on_child_exit(svcmgr_t *mgr, int pid, int exit_status,
                          uint64_t now_ms);

/*
 * Administrative control operations (used by IPC v2 /services/svc).
 * Return 0, -1 (unknown service), -2 (invalid service) or -3 (frozen:
 * the shutdown coordinator refuses new work, plan 0.10-03 §3.8/B20).
 */
int svcmgr_cmd_start(svcmgr_t *mgr, const char *name, uint64_t now_ms);
int svcmgr_cmd_stop(svcmgr_t *mgr, const char *name, uint64_t now_ms);
int svcmgr_cmd_restart(svcmgr_t *mgr, const char *name, uint64_t now_ms);

/* Shutdown freeze: no start/restart while set (STOP keeps working). */
void svcmgr_set_frozen(svcmgr_t *mgr, int frozen);
int svcmgr_is_frozen(const svcmgr_t *mgr);

/*
 * Drop the service named @name from the table (0 on success, -1 when it does
 * not exist).  Only valid before the manager starts anything: init uses it
 * to pick the display terminal or the kernel console, never both, right
 * after loading the boot profile.  Later entries keep a dense id order.
 */
int svcmgr_remove(svcmgr_t *mgr, const char *name);

/* Export snapshot records into @out (up to @max). Returns count written. */
uint32_t svcmgr_snapshot(const svcmgr_t *mgr, mupix_svc_info_t *out,
                         uint32_t max);

#endif /* MUPIX_SVCMGR_H */
