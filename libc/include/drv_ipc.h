// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef _MUPIX_DRV_IPC_H
#define _MUPIX_DRV_IPC_H

#include <stddef.h>
#include <stdint.h>

/*
 * MUPIX Driver Manager IPC v2 protocol & ABI (0.7-D).
 *
 * Published by user/drvmgr (supervised by PID 1 as a native proto=ipc2
 * service) at /services/drvmgr.
 *
 * Clients (drvctl, driver instances, diagnostic tools) open it with
 * service_open(DRV_SERVICE_NAME, ACCESS_IPC_CALL) and send 64-byte
 * mupix_ipc_msg_t calls with proto == DRV_IPC_PROTO.
 */

#define DRV_SERVICE_NAME      "drvmgr"
#define DRV_IPC_PROTO         0x44525601u

/* Host Driver SDK ABI version checked against manifest sdk_min..sdk_max. */
#define MUPIX_DRV_SDK_VERSION 1u

#define DRV_NAME_MAX          24u
#define DRV_EXEC_MAX          24u
#define DRV_IFACE_MAX         16u
#define DRV_DEV_NAME_MAX      32u
#define DRV_MAX_MANIFESTS     32u
#define DRV_MAX_BINDINGS      64u
#define DRV_LIST_BUF_SZ       8192u /* 64 x 128-byte records */

/* Driver Manager IPC v2 opcodes (low 32 bits of words[0]). */
#define DRV_OP_PING           1u /* returns pid, manifests, tracked, bound, seq */
#define DRV_OP_LIST_DRIVERS   2u /* fills SHM cap_fd with mupix_drv_manifest_info_t[] */
#define DRV_OP_LIST_BINDINGS  3u /* fills SHM cap_fd with mupix_drv_binding_info_t[] */
#define DRV_OP_BIND_REPORT    4u /* driver -> drvmgr: bind ok (0) or -errno */
#define DRV_OP_RESCAN         5u /* force full device_list resync & match pass */
#define DRV_OP_UNBIND         6u /* stop bound driver for dev_id (words[0]>>32) */
#define DRV_OP_REBIND         7u /* clear FAILED/UNBOUND and retry dev_id */

/* Match transport filter values. */
#define DRV_TRANSPORT_ANY     0u
#define DRV_TRANSPORT_PCI     1u
#define DRV_TRANSPORT_MMIO    2u
#define DRV_TRANSPORT_PIO     3u

/* Wildcard bus value in manifests (matches any bus_type). */
#define DRV_BUS_ANY           0u

/* Specificity tiers (higher value strictly outranks lower value). */
typedef enum drv_match_tier
{
    DRV_MATCH_NONE     = 0,
    DRV_MATCH_KIND     = 1, /* bus + kind */
    DRV_MATCH_CLASS    = 2, /* bus + class/mask */
    DRV_MATCH_VENDOR   = 3, /* bus + vendor + class/kind */
    DRV_MATCH_EXACT_ID = 4  /* bus + vendor + device */
} drv_match_tier_t;

/* Per-device binding lifecycle state. */
typedef enum drv_bind_state
{
    DRV_BIND_UNBOUND        = 0,
    DRV_BIND_AMBIGUOUS      = 1, /* >= 2 tied top candidates; kept unbound */
    DRV_BIND_KERNEL_OWNED   = 2, /* owned by an in-kernel driver */
    DRV_BIND_EXTERNAL_OWNED = 3, /* claimed outside drvmgr (e.g. legacy server) */
    DRV_BIND_BINDING        = 4, /* claimed + spawned via PID 1, awaiting report */
    DRV_BIND_BOUND          = 5, /* driver reported ready */
    DRV_BIND_FAILED         = 6, /* failed / restart budget exhausted */
    DRV_BIND_QUARANTINED    = 7  /* unquiesced DMA on crash/revoke; out of service */
} drv_bind_state_t;

/* Diagnostic error codes for binding records. */
typedef enum drv_error
{
    DRV_ERR_NONE             = 0,
    DRV_ERR_NO_MATCH         = 1,
    DRV_ERR_AMBIGUOUS        = 2,
    DRV_ERR_SDK_MISMATCH     = 3,
    DRV_ERR_CLAIM_BUSY       = 4,
    DRV_ERR_STALE_GEN        = 5,
    DRV_ERR_SPAWN_FAILED     = 6,
    DRV_ERR_BIND_TIMEOUT     = 7,
    DRV_ERR_DRIVER_REJECTED  = 8,
    DRV_ERR_DRIVER_CRASHED   = 9,
    DRV_ERR_BUDGET_EXHAUSTED = 10,
    DRV_ERR_QUARANTINED      = 11
} drv_error_t;

/* Manifest capability/matching bitflags. */
#define DRV_MANIFEST_ENABLED    (1u << 0)
#define DRV_MANIFEST_HAS_VENDOR (1u << 1)
#define DRV_MANIFEST_HAS_DEVICE (1u << 2)
#define DRV_MANIFEST_HAS_CLASS  (1u << 3)
#define DRV_MANIFEST_HAS_KIND   (1u << 4)
#define DRV_MANIFEST_REQ_MMIO   (1u << 5)
#define DRV_MANIFEST_REQ_PIO    (1u << 6)
#define DRV_MANIFEST_REQ_DMA    (1u << 7)
#define DRV_MANIFEST_REQ_IRQ    (1u << 8)

/* Binding flags. */
#define DRV_BIND_FLAG_BACKOFF   (1u << 0)
#define DRV_BIND_FLAG_MANUAL    (1u << 1) /* manually unbound via DRV_OP_UNBIND */

/*
 * Fixed-width 128-byte driver manifest snapshot entry (DRV_OP_LIST_DRIVERS).
 * Identical layout across i386, amd64 and riscv64.
 */
typedef struct mupix_drv_manifest_info
{
    char     name[DRV_NAME_MAX];      /* 0..23 */
    char     exec_path[DRV_EXEC_MAX]; /* 24..47 */
    char     iface[DRV_IFACE_MAX];    /* 48..63 */
    uint32_t bus_type;                /* 64..67 */
    uint32_t transport;               /* 68..71 */
    uint32_t kind;                    /* 72..75 */
    uint32_t vendor_id;               /* 76..79 */
    uint32_t device_id;               /* 80..83 */
    uint32_t class_code;              /* 84..87 */
    uint32_t class_mask;              /* 88..91 */
    uint32_t priority;                /* 92..95 */
    uint32_t sdk_min;                 /* 96..99 */
    uint32_t sdk_max;                 /* 100..103 */
    uint32_t flags;                   /* 104..107 */
    uint32_t bound_count;             /* 108..111 */
    uint32_t reserved[4];             /* 112..127 */
} mupix_drv_manifest_info_t;

_Static_assert(sizeof(mupix_drv_manifest_info_t) == 128,
               "mupix_drv_manifest_info_t ABI size must be 128 bytes");

/*
 * Fixed-width 128-byte device binding snapshot entry (DRV_OP_LIST_BINDINGS).
 * Identical layout across i386, amd64 and riscv64.
 */
typedef struct mupix_drv_binding_info
{
    uint32_t dev_id;                       /* 0..3 */
    uint32_t dev_gen;                      /* 4..7 */
    uint32_t owner_gen;                    /* 8..11 */
    uint32_t bus_type;                     /* 12..15 */
    uint32_t kind;                         /* 16..19 */
    uint32_t vendor_id;                    /* 20..23 */
    uint32_t device_id;                    /* 24..27 */
    uint32_t class_code;                   /* 28..31 */
    uint64_t bus_addr;                     /* 32..39 */
    uint32_t bind_state;                   /* 40..43: drv_bind_state_t */
    uint32_t match_tier;                   /* 44..47: drv_match_tier_t */
    uint32_t last_error;                   /* 48..51: drv_error_t */
    int32_t  driver_pid;                   /* 52..55: active pid or -1 */
    uint32_t candidate_count;              /* 56..59 */
    uint32_t restarts;                     /* 60..63 */
    uint32_t flags;                        /* 64..67 */
    uint32_t reserved;                     /* 68..71 */
    char     dev_name[DRV_DEV_NAME_MAX];   /* 72..103 */
    char     driver_name[DRV_NAME_MAX];    /* 104..127 */
} mupix_drv_binding_info_t;

_Static_assert(sizeof(mupix_drv_binding_info_t) == 128,
               "mupix_drv_binding_info_t ABI size must be 128 bytes");

static inline const char *drv_bind_state_str(uint32_t state)
{
    switch (state)
    {
    case DRV_BIND_UNBOUND:        return "UNBOUND";
    case DRV_BIND_AMBIGUOUS:      return "AMBIGUOUS";
    case DRV_BIND_KERNEL_OWNED:   return "KERNEL";
    case DRV_BIND_EXTERNAL_OWNED: return "EXTERNAL";
    case DRV_BIND_BINDING:        return "BINDING";
    case DRV_BIND_BOUND:          return "BOUND";
    case DRV_BIND_FAILED:         return "FAILED";
    case DRV_BIND_QUARANTINED:    return "QUARANTINED";
    default:                      return "UNKNOWN";
    }
}

static inline const char *drv_error_str(uint32_t err)
{
    switch (err)
    {
    case DRV_ERR_NONE:             return "none";
    case DRV_ERR_NO_MATCH:         return "no-match";
    case DRV_ERR_AMBIGUOUS:        return "ambiguous";
    case DRV_ERR_SDK_MISMATCH:     return "sdk-mismatch";
    case DRV_ERR_CLAIM_BUSY:       return "claim-busy";
    case DRV_ERR_STALE_GEN:        return "stale-gen";
    case DRV_ERR_SPAWN_FAILED:     return "spawn-failed";
    case DRV_ERR_BIND_TIMEOUT:     return "bind-timeout";
    case DRV_ERR_DRIVER_REJECTED:  return "rejected";
    case DRV_ERR_DRIVER_CRASHED:   return "crashed";
    case DRV_ERR_BUDGET_EXHAUSTED: return "budget-exhausted";
    case DRV_ERR_QUARANTINED:      return "quarantined";
    default:                       return "unknown";
    }
}

static inline const char *drv_match_tier_str(uint32_t tier)
{
    switch (tier)
    {
    case DRV_MATCH_NONE:     return "none";
    case DRV_MATCH_KIND:     return "kind";
    case DRV_MATCH_CLASS:    return "class";
    case DRV_MATCH_VENDOR:   return "vendor";
    case DRV_MATCH_EXACT_ID: return "exact-id";
    default:                 return "unknown";
    }
}

static inline const char *drv_bus_str(uint32_t bus_type)
{
    switch (bus_type)
    {
    case 0u: return "any";
    case 1u: return "pci";
    case 2u: return "virtio-mmio";
    case 3u: return "platform";
    case 4u: return "isa";
    case 5u: return "virtual";
    default: return "unknown";
    }
}

static inline const char *drv_kind_str(uint32_t kind)
{
    switch (kind)
    {
    case 1u: return "block";
    case 2u: return "net";
    case 3u: return "gpu";
    case 4u: return "input";
    case 5u: return "audio";
    case 6u: return "usb";
    default: return "other";
    }
}

#endif /* _MUPIX_DRV_IPC_H */
