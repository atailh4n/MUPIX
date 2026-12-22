// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/init/rootmount.h - root/usb selection from PID 1's boot arguments.
 *
 * Plan 0.10-03 section 3.5: init consumes argv, validates rootflags/
 * usrflags, resolves root= (ramfs/empty/UUID/PARTUUID//dev) against the
 * block server's partition list and the filesystem server's FAT32 probe,
 * mounts the result at /.newroot, switches root, chdir("/") and finally
 * mounts usr= over /usr.
 *
 * The parsing and matching helpers are pure (host-testable).  The step
 * function drives a non-blocking state machine from init's main loop and
 * is compiled out of host tests.
 */
#ifndef MUPIX_ROOTMOUNT_H
#define MUPIX_ROOTMOUNT_H

#include <fs_ipc.h>
#include <mount.h>
#include <stdint.h>

#define RM_VALUE_MAX 256u

/* Diagnostic codes printed as "init: root=<value>: <CODE>". */
#define RM_E_NOTFOUND   "E_NOTFOUND"
#define RM_E_AMBIGUOUS  "E_AMBIGUOUS"
#define RM_E_BADFLAGS   "E_BADFLAGS"
#define RM_E_PROBE      "E_PROBE_FAILED"
#define RM_E_READONLY   "E_READONLY_FS"
#define RM_E_TIMEOUT    "E_TIMEOUT"
#define RM_E_SWITCH     "E_SWITCH_FAILED"

typedef enum rm_root_kind {
    RM_ROOT_RAMFS = 0,
    RM_ROOT_UUID,
    RM_ROOT_PARTUUID,
    RM_ROOT_DEV,
    RM_ROOT_BAD            /* not one of the B5 forms */
} rm_root_kind_t;

typedef struct rm_root_spec {
    rm_root_kind_t kind;
    int given;               /* a root=/usr= argument was present */
    char raw[RM_VALUE_MAX];  /* the full value as given */
    char value[RM_VALUE_MAX];/* the part after the prefix */
} rm_root_spec_t;

typedef struct rm_flags {
    int given;               /* rootflags=/usrflags= present */
    char text[RM_VALUE_MAX]; /* the raw flag list, for diagnostics */
    int bad;                 /* an unknown flag or a bad value was seen */
    int ro_explicit;
    int rw_explicit;
    uint32_t mount_flags;    /* MS_* */
    uint32_t uid;
    uint32_t gid;
    uint16_t fmask;
    uint16_t dmask;
} rm_flags_t;

typedef struct rootmount {
    rm_root_spec_t root;
    rm_root_spec_t usr;
    rm_flags_t root_flags;
    rm_flags_t usr_flags;
    uint32_t rootdelay;      /* seconds, 0..30 */

    /* Runtime state (rootmount_step). */
    uint8_t phase;
    uint8_t deadline_set;
    uint8_t root_flags_ignored;
    uint64_t deadline_ms;
    uint32_t attempts;
} rootmount_t;

/* Parse PID 1 argv (argv[0] is the init path).  Unknown keys are ignored. */
void rootmount_parse(rootmount_t *rm, int argc, char *const argv[]);

/* Apply the B8 defaults (ro/nosuid, FAT masks).  Call once after parsing. */
void rootmount_defaults(rootmount_t *rm);

/* 1 when root= selects a disk volume (given and not ramfs/empty). */
int rootmount_wants_disk(const rootmount_t *rm);

/* 1 when any volume resolution (root disk or usr) is requested. */
int rootmount_uses_volumes(const rootmount_t *rm);

/* Parse one comma-separated flag list ("ro,nosuid,uid=0,fmask=0133"). */
void rm_parse_flags(const char *text, rm_flags_t *out);

/* "XXXX-XXXX" of a FAT volume serial (high word first). */
void rm_serial_text(uint32_t serial, char out[10]);

/* Canonical GUID text of raw on-disk (mixed-endian) bytes. */
int rm_guid_text(const uint8_t guid[16], char *out, size_t cap);

/* PARTUUID text of a probe reply (GPT GUID or MBR signature-slot). */
int rm_partuuid_text(const fs_volume_rep_t *rep, char *out, size_t cap);

/*
 * Does @spec select the device @dev_name described by @rep?  Returns 1 on
 * a match, 0 otherwise.
 */
int rootmount_matches(const rm_root_spec_t *spec, const char *dev_name,
                      const fs_volume_rep_t *rep);

/* Parsed flag set to mount data (uid/gid/masks) and MS_* flags. */
void rm_fill_mount_data(const rm_flags_t *flags, mount_userfs_data_t *data);

/* ------------------------------------------------------------------ */
/* Runtime (init only; omitted from host tests)                        */
/* ------------------------------------------------------------------ */

typedef struct rm_actions {
    void *ctx;
    /* "init: <what>=<value>: <code>" on the console. */
    void (*diag)(void *ctx, const char *what, const char *value,
                 const char *code);
    /* A plain progress/warning line. */
    void (*note)(void *ctx, const char *msg);
} rm_actions_t;

typedef struct rm_runtime {
    int block_ep;            /* init's handle to the block service, or -1 */
    int fs_ep;               /* init's handle to the filesystem service, or -1 */
    const char *block_name;  /* block service name ("block") */
    uint64_t now_ms;
} rm_runtime_t;

/*
 * Advance root/usr selection.  Returns 0 while waiting or retrying and 1
 * when the flow is finished (root+usr mounted, or a terminal diagnostic
 * left init on the initrd).
 */
int rootmount_step(rootmount_t *rm, const rm_runtime_t *rt,
                   const rm_actions_t *act);

#endif /* MUPIX_ROOTMOUNT_H */
