// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef _MUPIX_SVC_IPC_H
#define _MUPIX_SVC_IPC_H

#include <stdint.h>
#include <stddef.h>

/*
 * MUPIX Service Manager IPC v2 control protocol (0.7-B).
 *
 * Published by persistent PID 1 (user/init) at /services/svc.
 * Clients open it with service_open("svc", ACCESS_IPC_CALL) and send
 * 64-byte mupix_ipc_msg_t requests using proto == SVC_IPC_PROTO.
 *
 * Single-service operations (STATUS, START, STOP, RESTART) pack the
 * NUL-terminated service name directly into words[1..3] (24 bytes), so
 * no shared memory is required.  LIST fills a caller-provided SHM page
 * with mupix_svc_info_t records (64 bytes each).
 */

#define SVC_SERVICE_NAME "svc"
#define SVC_IPC_PROTO    0x53564301u

#define SVC_NAME_MAX     24u
#define SVC_PUB_MAX      16u
#define SVC_LIST_MAX     32u
#define SVC_LIST_BUF_SZ  4096u

/* Control opcodes carried in words[0] (low 16 bits; low 32 bits for legacy ops). */
#define SVC_OP_READY      1u  /* native IPC v2 service readiness handshake */
#define SVC_OP_LIST       2u  /* snapshot all services into cap_fd SHM page */
#define SVC_OP_STATUS     3u  /* query one service by name (words[1..3]) */
#define SVC_OP_START      4u  /* start a stopped/failed service by name */
#define SVC_OP_STOP       5u  /* stop a service + dependents in reverse order */
#define SVC_OP_RESTART    6u  /* stop + restart a service (+ dependents) */
#define SVC_OP_PING       7u  /* query PID 1 pid and service counters */
#define SVC_OP_SPAWN_DRV  8u  /* spawn driver instance via PID 1 with claim cap */
#define SVC_OP_STOP_DRV   9u  /* signal a PID 1-spawned driver instance */
#define SVC_OP_DRV_STATUS 10u /* poll exit status of a PID 1-spawned driver */
#define SVC_OP_LIST_DRVS  11u /* snapshot live PID 1-spawned driver instances */
#define SVC_OP_POWER     12u /* run the PID 1 shutdown coordinator */

/* Driver process status values returned by SVC_OP_DRV_STATUS in words[1]. */
#define SVC_DRV_STATE_UNKNOWN 0u
#define SVC_DRV_STATE_RUNNING 1u
#define SVC_DRV_STATE_EXITED  2u

#define SVC_DRV_EXEC_MAX 20u
#define SVC_DRV_LIST_MAX 32u

/*
 * Fixed-width 64-byte driver instance record returned by SVC_OP_LIST_DRVS.
 * Allows a restarted drvmgr to adopt live PID 1-supervised driver instances
 * instead of losing control of them as EXTERNAL owners.  Exited instances
 * stay listed (state EXITED, exit_status filled) until drvmgr consumes their
 * record with SVC_OP_DRV_STATUS, so an exit status is never overwritten
 * before it is polled.
 */
typedef struct mupix_svc_drv_info
{
    int32_t  pid;                         /* 0..3:   driver process PID */
    uint32_t state;                       /* 4..7:   SVC_DRV_STATE_* */
    uint32_t dev_id;                      /* 8..11:  claimed device id */
    uint32_t dev_gen;                     /* 12..15: claimed device generation */
    uint32_t owner_gen;                   /* 16..19: claimed ownership generation */
    int32_t  exit_status;                 /* 20..23: exit status when EXITED */
    char     exec_path[SVC_DRV_EXEC_MAX]; /* 24..43: driver executable path */
    uint32_t reserved[5];                 /* 44..63: zero-padded ABI reserve */
} mupix_svc_drv_info_t;

_Static_assert(sizeof(mupix_svc_drv_info_t) == 64,
               "mupix_svc_drv_info_t ABI size must be 64 bytes");

/* Pack/unpack SVC_OP_SPAWN_DRV words[0]: op (16) | dev_id (16) | dev_gen (32). */
static inline uint64_t svc_spawn_drv_word0(uint32_t dev_id, uint32_t dev_gen)
{
    return (uint64_t)SVC_OP_SPAWN_DRV |
           (((uint64_t)(dev_id & 0xFFFFu)) << 16) |
           (((uint64_t)dev_gen) << 32);
}

static inline uint32_t svc_spawn_drv_dev_id(uint64_t w0)
{
    return (uint32_t)((w0 >> 16) & 0xFFFFu);
}

static inline uint32_t svc_spawn_drv_dev_gen(uint64_t w0)
{
    return (uint32_t)(w0 >> 32);
}

/*
 * Pack owner_gen (32-bit, low half of words[1]) and up to 19 chars + NUL of
 * exec_path (high 4 bytes of words[1] plus words[2..3]) for SVC_OP_SPAWN_DRV.
 */
static inline void svc_ipc_pack_drv_exec(uint64_t words[4], uint32_t owner_gen,
                                         const char *path)
{
    uint8_t buf[SVC_DRV_EXEC_MAX];
    size_t i = 0;

    for (size_t k = 0; k < SVC_DRV_EXEC_MAX; k++)
        buf[k] = 0;
    if (path)
    {
        while (i + 1 < SVC_DRV_EXEC_MAX && path[i] != '\0')
        {
            buf[i] = (uint8_t)path[i];
            i++;
        }
    }

    uint64_t w1 = (uint64_t)owner_gen;
    for (int b = 0; b < 4; b++)
        w1 |= ((uint64_t)buf[b]) << (32 + b * 8);
    words[1] = w1;

    uint64_t w2 = 0, w3 = 0;
    for (int b = 0; b < 8; b++)
    {
        w2 |= ((uint64_t)buf[4 + b]) << (b * 8);
        w3 |= ((uint64_t)buf[12 + b]) << (b * 8);
    }
    words[2] = w2;
    words[3] = w3;
}

static inline void svc_ipc_unpack_drv_exec(const uint64_t words[4],
                                           uint32_t *out_owner_gen,
                                           char out[SVC_DRV_EXEC_MAX])
{
    if (out_owner_gen)
        *out_owner_gen = (uint32_t)(words[1] & 0xFFFFFFFFu);

    for (int b = 0; b < 4; b++)
        out[b] = (char)((words[1] >> (32 + b * 8)) & 0xFFu);
    for (int b = 0; b < 8; b++)
    {
        out[4 + b] = (char)((words[2] >> (b * 8)) & 0xFFu);
        out[12 + b] = (char)((words[3] >> (b * 8)) & 0xFFu);
    }
    out[SVC_DRV_EXEC_MAX - 1] = '\0';
}

/* ------------------------------------------------------------------ */
/* SVC_OP_POWER: PID 1 shutdown coordinator (plan 0.10-03 §3.8)        */
/* ------------------------------------------------------------------ */
/*
 * words[0] = SVC_OP_POWER | ((uint64_t)mode << 32)
 * words[1] = flags (SVC_POWER_F_*)
 *
 * The coordinator freezes service management, brings sessions and client
 * services down, detaches log storage, syncs and unmounts every filesystem
 * volume, stops fs and block (flushing the block cache first), unbinds
 * drivers, verifies DMA quiescence and only then powers off or resets.
 * poweroff/reboot do not reply on success (the machine goes away).  On
 * failure, and for quiesce, the reply is:
 *
 *   words[0] int32 status (0 or a negative errno)
 *   words[1] last phase (svc_power_phase_t)
 *   words[2] stopped services
 *   words[3] unbound drivers
 *   words[4] synced volumes
 *   words[5] quarantined devices
 *
 * A failed sync/flush aborts the power off with -EIO unless SVC_POWER_F_FORCE
 * is set (explicit second confirmation).  A quiesce request runs the same
 * chain through DMA verification but never powers the machine off.
 */
#define SVC_POWER_OFF     0u
#define SVC_POWER_REBOOT  1u
#define SVC_POWER_QUIESCE 2u

#define SVC_POWER_F_FORCE (1u << 0)

/* Constant expression form, usable in static initializers. */
#define SVC_POWER_W0(mode) \
    ((uint64_t)SVC_OP_POWER | ((uint64_t)(mode) << 32))

static inline uint64_t svc_power_word0(uint32_t mode)
{
    return SVC_POWER_W0(mode);
}

static inline uint32_t svc_power_mode(uint64_t w0)
{
    return (uint32_t)(w0 >> 32);
}

/* Coordinator phases, in execution order (reply words[1]). */
#define SVC_POWER_PHASE_NONE          0u
#define SVC_POWER_PHASE_REQUESTED     1u
#define SVC_POWER_PHASE_FREEZE        2u
#define SVC_POWER_PHASE_SESSIONS_DOWN 3u
#define SVC_POWER_PHASE_SYNC          4u
#define SVC_POWER_PHASE_UNMOUNT       5u
#define SVC_POWER_PHASE_STOP_FS       6u
#define SVC_POWER_PHASE_FLUSH_BLOCK   7u
#define SVC_POWER_PHASE_STOP_BLOCK    8u
#define SVC_POWER_PHASE_UNBIND        9u
#define SVC_POWER_PHASE_DMA_VERIFY   10u
#define SVC_POWER_PHASE_FINAL_LOG    11u
#define SVC_POWER_PHASE_POWER_OFF    12u
#define SVC_POWER_PHASE_RESET       13u
#define SVC_POWER_PHASE_ABORT       14u

static inline const char *svc_power_phase_str(uint32_t phase)
{
    switch (phase)
    {
    case SVC_POWER_PHASE_NONE:          return "NONE";
    case SVC_POWER_PHASE_REQUESTED:     return "REQUESTED";
    case SVC_POWER_PHASE_FREEZE:        return "FREEZE";
    case SVC_POWER_PHASE_SESSIONS_DOWN: return "SESSIONS_DOWN";
    case SVC_POWER_PHASE_SYNC:          return "SYNC";
    case SVC_POWER_PHASE_UNMOUNT:       return "UNMOUNT";
    case SVC_POWER_PHASE_STOP_FS:       return "STOP_FS";
    case SVC_POWER_PHASE_FLUSH_BLOCK:   return "FLUSH_BLOCK";
    case SVC_POWER_PHASE_STOP_BLOCK:    return "STOP_BLOCK";
    case SVC_POWER_PHASE_UNBIND:        return "UNBIND";
    case SVC_POWER_PHASE_DMA_VERIFY:    return "DMA_VERIFY";
    case SVC_POWER_PHASE_FINAL_LOG:     return "FINAL_LOG";
    case SVC_POWER_PHASE_POWER_OFF:     return "POWER_OFF";
    case SVC_POWER_PHASE_RESET:         return "RESET";
    case SVC_POWER_PHASE_ABORT:         return "ABORT";
    default:                           return "UNKNOWN";
    }
}

/*
 * The IPC v2 envelope carries four 64-bit words, so the coordinator's
 * six-word summary is packed: words[2] = stopped | (unbound << 32) and
 * words[3] = synced | (quarantine << 32), each count 16 bits.
 */
static inline uint64_t svc_power_pack_counts(uint32_t lo, uint32_t hi)
{
    return (uint64_t)(lo & 0xFFFFu) | ((uint64_t)(hi & 0xFFFFu) << 32);
}

static inline uint32_t svc_power_unpack_count_lo(uint64_t w)
{
    return (uint32_t)(w & 0xFFFFu);
}

static inline uint32_t svc_power_unpack_count_hi(uint64_t w)
{
    return (uint32_t)((w >> 32) & 0xFFFFu);
}

/* Stable name of a control op for logs and audit records. */
static inline const char *svc_op_name(uint32_t op)
{
    switch (op)
    {
    case SVC_OP_READY:     return "ready";
    case SVC_OP_LIST:      return "list";
    case SVC_OP_STATUS:    return "status";
    case SVC_OP_START:     return "start";
    case SVC_OP_STOP:      return "stop";
    case SVC_OP_RESTART:   return "restart";
    case SVC_OP_PING:      return "ping";
    case SVC_OP_SPAWN_DRV: return "spawn-drv";
    case SVC_OP_STOP_DRV:  return "stop-drv";
    case SVC_OP_DRV_STATUS: return "drv-status";
    case SVC_OP_LIST_DRVS: return "list-drvs";
    case SVC_OP_POWER:     return "power";
    default:               return "unknown";
    }
}

static inline const char *svc_power_mode_str(uint32_t mode)
{
    switch (mode)
    {
    case SVC_POWER_OFF:     return "poweroff";
    case SVC_POWER_REBOOT:  return "reboot";
    case SVC_POWER_QUIESCE: return "quiesce";
    default:               return "invalid";
    }
}

/* Service lifecycle states (shared between svcmgr and svcctl). */
typedef enum svc_state
{
    SVC_STATE_STOPPED  = 0,
    SVC_STATE_WAITING  = 1,
    SVC_STATE_STARTING = 2,
    SVC_STATE_READY    = 3,
    SVC_STATE_STOPPING = 4,
    SVC_STATE_BACKOFF  = 5,
    SVC_STATE_FAILED   = 6,
    SVC_STATE_INVALID  = 7
} svc_state_t;

/* Diagnostic error codes for last_error. */
typedef enum svc_error
{
    SVC_ERR_NONE             = 0,
    SVC_ERR_INVALID_PROFILE  = 1,
    SVC_ERR_MISSING_DEP      = 2,
    SVC_ERR_CYCLE            = 3,
    SVC_ERR_EXEC             = 4,
    SVC_ERR_READY_TIMEOUT    = 5,
    SVC_ERR_EARLY_EXIT       = 6,
    SVC_ERR_CRASH            = 7,
    SVC_ERR_BUDGET_EXHAUSTED = 8,
    SVC_ERR_BAD_READY        = 9
} svc_error_t;

#define SVC_INFO_FLAG_OPTIONAL (1u << 0)
#define SVC_INFO_FLAG_SESSION  (1u << 1)

/*
 * Fixed-width 64-byte service snapshot entry returned by SVC_OP_LIST.
 * Identical layout on i386, amd64 and riscv64.
 */
typedef struct mupix_svc_info
{
    char     name[SVC_NAME_MAX];    /* 0..23:  service name (NUL-terminated) */
    char     publish[SVC_PUB_MAX];  /* 24..39: /services/<publish> or "" */
    uint32_t state;                 /* 40..43: svc_state_t */
    int32_t  pid;                   /* 44..47: active pid or -1 */
    uint32_t generation;            /* 48..51: current generation */
    uint32_t restarts;              /* 52..55: total restart count */
    uint32_t last_error;            /* 56..59: svc_error_t */
    uint32_t flags;                 /* 60..63: SVC_INFO_FLAG_* */
} mupix_svc_info_t;

_Static_assert(sizeof(mupix_svc_info_t) == 64,
               "mupix_svc_info_t ABI size must be 64 bytes");

/* Pack up to 23 bytes of @name + NUL into msg->words[1..3]. */
static inline void svc_ipc_pack_name(uint64_t words[4], const char *name)
{
    uint8_t buf[SVC_NAME_MAX];
    size_t i = 0;

    for (size_t k = 0; k < SVC_NAME_MAX; k++)
        buf[k] = 0;

    if (name)
    {
        while (i + 1 < SVC_NAME_MAX && name[i] != '\0')
        {
            buf[i] = (uint8_t)name[i];
            i++;
        }
    }

    for (int w = 0; w < 3; w++)
    {
        uint64_t v = 0;
        for (int b = 0; b < 8; b++)
            v |= ((uint64_t)buf[w * 8 + b]) << (b * 8);
        words[1 + w] = v;
    }
}

/* Unpack a NUL-terminated service name from msg->words[1..3]. */
static inline void svc_ipc_unpack_name(const uint64_t words[4],
                                       char out[SVC_NAME_MAX])
{
    for (int w = 0; w < 3; w++)
    {
        const uint64_t v = words[1 + w];
        for (int b = 0; b < 8; b++)
            out[w * 8 + b] = (char)((v >> (b * 8)) & 0xFFu);
    }
    out[SVC_NAME_MAX - 1] = '\0';
}

static inline const char *svc_state_str(uint32_t state)
{
    switch (state)
    {
    case SVC_STATE_STOPPED:  return "STOPPED";
    case SVC_STATE_WAITING:  return "WAITING";
    case SVC_STATE_STARTING: return "STARTING";
    case SVC_STATE_READY:    return "READY";
    case SVC_STATE_STOPPING: return "STOPPING";
    case SVC_STATE_BACKOFF:  return "BACKOFF";
    case SVC_STATE_FAILED:   return "FAILED";
    case SVC_STATE_INVALID:  return "INVALID";
    default:                 return "UNKNOWN";
    }
}

static inline const char *svc_error_str(uint32_t err)
{
    switch (err)
    {
    case SVC_ERR_NONE:             return "none";
    case SVC_ERR_INVALID_PROFILE:  return "invalid-profile";
    case SVC_ERR_MISSING_DEP:      return "missing-dep";
    case SVC_ERR_CYCLE:            return "dep-cycle";
    case SVC_ERR_EXEC:             return "exec-failed";
    case SVC_ERR_READY_TIMEOUT:    return "ready-timeout";
    case SVC_ERR_EARLY_EXIT:       return "early-exit";
    case SVC_ERR_CRASH:            return "crashed";
    case SVC_ERR_BUDGET_EXHAUSTED: return "restart-budget";
    case SVC_ERR_BAD_READY:        return "bad-ready";
    default:                       return "unknown";
    }
}

#endif /* _MUPIX_SVC_IPC_H */
