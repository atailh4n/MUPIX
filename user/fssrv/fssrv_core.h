// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/fssrv/fssrv_core.h - Portable userspace FAT32 filesystem server core.
 *
 * Compiled into both the ring-3 fssrv binary and host-side tests without any
 * kernel headers.  Owns partition scanning (superfloppy/MBR/GPT via libblock),
 * FAT32 volume mounting, read-only & DAC permission enforcement, refcounted
 * open-file table with generation + secret verification, dead-PID reclamation,
 * and fail-closed detachment on block driver loss (never retrying uncertain
 * writes).
 */
#ifndef MUPIX_FSSRV_CORE_H
#define MUPIX_FSSRV_CORE_H

#include <fs_ipc.h>
#include <mount.h>
#include <security.h>
#include <userfs.h>
#include <libblock/block.h>
#include <libblock/partition.h>
#include <libfat32/fat32.h>
#include <stdint.h>

#define FSSRV_MAX_FILES   64u
#define FSSRV_MAX_HOLDERS  8u

/* Open volumes a single server instance can serve at once (root + /usr + …). */
#define FSSRV_MAX_VOLUMES  8u

/* Longest device spec a volume request carries. */
#define FSSRV_VOL_DEV_MAX 64u

typedef struct fssrv_ops {
    /* Return a non-zero 64-bit random secret (for server_gen / file secrets). */
    uint64_t (*rand64)(void *ctx);

    /* Flush underlying block cache after metadata/data mutation (optional). */
    int (*flush)(void *ctx);

    /* Return 1 if @pid is still alive, 0 if definitely dead (-ESRCH). */
    int (*pid_alive)(void *ctx, int pid);

    /*
     * Retrieve and clear the last negative errno reported by the underlying
     * block transport (e.g. -EPIPE, -ENODEV, -EROFS, -ETIMEDOUT), or 0.
     */
    int (*take_block_errno)(void *ctx);

    /* Release a volume's caller-owned transport (optional). */
    void (*release_backend)(void *ctx, void *backend);
} fssrv_ops_t;

typedef struct fssrv_file {
    uint8_t  used;
    uint8_t  entry_valid;
    uint16_t holder_count;
    uint32_t file_gen;
    uint64_t secret;
    uint32_t refcount;
    uint32_t pending_fork;
    int32_t  holders[FSSRV_MAX_HOLDERS];
    uint32_t type;          /* FS_S_IFREG / FS_S_IFDIR */
    uint32_t flags;         /* O_RDONLY / O_WRONLY / O_RDWR / O_APPEND */
    uint32_t first_cluster;
    uint32_t size;
    uint32_t pos;
    uint32_t attributes;
    uint32_t dir_cluster;
    uint32_t entry_offset;
    uint32_t volume_id;     /* volume the file was opened on */
} fssrv_file_t;

typedef struct fssrv_volume {
    uint8_t  used;
    uint8_t  mounted;
    uint8_t  read_only;
    uint8_t  unmounting; /* FS_OP_UNMOUNT asked: no new opens */
    uint32_t id;       /* volume_id reported to mount data and file tokens */
    uint32_t refcount; /* FS_OP_OPEN_VOLUME references sharing this volume */
    mount_sec_t mount_sec;
    partition_subdev_t part_subdev;
    fat32_volume_t fat;
    char desc[96];
    char dev[FSSRV_VOL_DEV_MAX]; /* block service the volume came from */
    uint32_t partition;          /* 0 = whole device, 1..n */
    void *backend;               /* caller-owned transport for this volume */
} fssrv_volume_t;

typedef struct fssrv_state {
    const fssrv_ops_t *ops;
    void *ops_ctx;

    char mount_path[FS_MOUNT_PATH_MAX];

    uint32_t server_gen;
    uint32_t next_file_gen;
    uint32_t next_vol_id;

    /*
     * Every open volume keeps its own FAT32 mount, synthetic metadata and
     * mount flags: root and /usr are mounted with different policies from
     * the same server.  @cur is the volume of the request being served;
     * callers serialize the core, so one pointer is enough.
     */
    fssrv_volume_t volumes[FSSRV_MAX_VOLUMES];
    fssrv_volume_t *cur;

    fssrv_file_t files[FSSRV_MAX_FILES];
} fssrv_state_t;

typedef struct fssrv_reply {
    int32_t  status;
    uint64_t word1;
    uint64_t word2;
    uint64_t word3;
    int      emit_token;
    fs_fd_token_t token;
} fssrv_reply_t;

/* Normalize and validate a mount path (must be "/...", never "/"). */
int fssrv_normalize_mount_path(const char *in, char *out, size_t cap);

/* Initialize server state with configured @mount_path (default "/disk"). */
int fssrv_core_init(fssrv_state_t *st, const char *mount_path,
                    const fssrv_ops_t *ops, void *ops_ctx);

/*
 * Mount a FAT32 filesystem from @raw_dev into a fresh volume slot:
 *   @partition_index == 0: try superfloppy BPB at LBA 0, else scan MBR/GPT
 *                          and mount the first valid FAT32 partition.
 *   @partition_index >= 1: scan MBR/GPT and mount that 1-based partition.
 *   @force_ro != 0:        mount read-only regardless of device write hook.
 *
 * Returns 0 on success or a negative errno (-EIO on corrupt partition table,
 * -ENODEV if no FAT32 volume found, -ENOENT if partition_index out of range).
 */
int fssrv_core_mount(fssrv_state_t *st, block_device_t *raw_dev,
                     uint32_t partition_index, int force_ro);

/*
 * Open (mount) a volume and return its volume_id.  A second open of the
 * same @dev/@partition shares the existing volume (refcount) and returns
 * the same id.  @sec is the mount's synthetic metadata policy (NULL keeps
 * the FAT32 defaults).  @volume_id may be NULL.
 */
int fssrv_core_open_volume(fssrv_state_t *st, block_device_t *raw_dev,
                          uint32_t partition_index, int force_ro,
                          const mount_sec_t *sec, const char *dev,
                          void *backend, uint32_t *volume_id);

/* Release one reference; the last one detaches the volume. */
int fssrv_core_close_volume(fssrv_state_t *st, uint32_t volume_id);

/*
 * Prepare or finish a volume unmount (FS_OP_UNMOUNT, plan 0.10-03 B21).
 * Marks the volume as unmounting first, so no new OPEN is accepted even
 * when it fails.  @open_handles receives the number of open file handles
 * (dup references counted).  Returns 0 when the volume was detached,
 * -EBUSY with @open_handles > 0, or another negative errno.
 */
int fssrv_core_unmount(fssrv_state_t *st, uint32_t volume_id,
                       uint32_t *open_handles);

/*
 * Probe the volume at @partition_index of @raw_dev without mounting it.
 * Fills @probe with the validated FAT32 geometry and, when the device has a
 * partition table, @part_out / @disk_out with the entry's identity.
 * Returns 0, -ENODEV (no FAT32), -ENOENT (no such partition), -EIO or
 * -EINVAL.
 */
int fssrv_core_probe(block_device_t *raw_dev, uint32_t partition_index,
                     fat32_probe_t *probe, partition_t *part_out,
                     partition_disk_t *disk_out);

/* The volume serving @volume_id (0 = the first open volume), or NULL. */
fssrv_volume_t *fssrv_core_select(fssrv_state_t *st, uint32_t volume_id);

/* The volume of the request being served (NULL before the first select). */
fssrv_volume_t *fssrv_core_current(fssrv_state_t *st);

/* Detach the mounted volume and invalidate all existing open file handles. */
void fssrv_core_detach(fssrv_state_t *st);

/* Reclaim open-file slots whose holder PIDs are all dead. Returns freed count. */
uint32_t fssrv_core_sweep_dead(fssrv_state_t *st);

/*
 * FAT32 ACL synthesis (Auth-A K10).  The volume stores no ACLs, so
 * acl_get returns the three-entry ACL its synthesized mode implies
 * (USER_OBJ/GROUP_OBJ/OTHER, referenced through @out) and acl_set always
 * reports -ENOTSUP.  Owner and mode come from the mount record.
 */
int fssrv_acl_get(const fssrv_state_t *st, uint32_t type, uint32_t attributes,
                  acl_t **out);
int fssrv_acl_set(const fssrv_state_t *st, const acl_t *acl);

/*
 * Dispatch one IPC v2 request.
 * @buf / @buf_size describe the mapped client SHM buffer (or NULL/0 when
 * no capability was attached).  @caller is the kernel-certified peer
 * credential of the requesting process (never the uid the request
 * declares).  Fills @rep.
 */
void fssrv_core_handle(fssrv_state_t *st, const uint64_t req_words[4],
                       uint8_t *buf, uint32_t buf_size, const cred_t *caller,
                       fssrv_reply_t *rep);

/*
 * Dispatch one userfs request (task 02 V5).  @payload is the request
 * payload area of the shared window and @rep_payload the reply area;
 * @caller is the credential snapshot the kernel put in the request.
 */
void fssrv_core_handle_ufs(fssrv_state_t *st, const ufs_req_t *req,
                          const uint8_t *payload, uint32_t payload_len,
                          const cred_t *caller, ufs_rep_t *rep,
                          uint8_t *rep_payload, uint32_t rep_cap);

#endif /* MUPIX_FSSRV_CORE_H */
