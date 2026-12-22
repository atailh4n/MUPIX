// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libc/include/fs_ipc.h
#ifndef FS_IPC_H
#define FS_IPC_H

#include <stdint.h>

/*
 * Filesystem-server protocol v2 (user/fssrv, libc/src/fsclient.c; sdk/ABI.md).
 *
 * Speaks IPC v2 (FS_V2_IPC_PROTO) over a server endpoint (e.g. /services/fs).
 * Every request is a synchronous ipc_call_v2() with a bounded deadline so:
 *   - concurrent clients never interleave replies;
 *   - server death wakes all blocked callers immediately with -EPIPE;
 *   - buffer sizes are validated with shm_size(cap_fd) on every transfer;
 *   - every open-file handle carries (server_gen, vol_gen, file_id, file_gen,
 *     secret) so stale handles from a dead server or replaced disk are
 *     always rejected (-ENODEV / -EBADF).
 *
 * POSIX FD INHERITANCE (MXFD token):
 *   When FS_OPEN_WANT_TOKEN is set in FS_OP_OPEN flags, fssrv returns a
 *   read-only 1-page SHM capability containing fs_fd_token_t (magic "MXFD")
 *   in rep.cap_fd.  The client keeps that kernel descriptor in its process
 *   fd_map[], so dup/dup2/dup3/fcntl/FD_CLOEXEC/fork/execve operate on real
 *   kernel descriptor numbers while I/O routes through fssrv.
 */

#define FS_V2_IPC_PROTO   0x46535632u /* "FSV2" */
#define FS_V2_VERSION     2u
#define FS_FD_TOKEN_MAGIC 0x4D584644u /* "MXFD" */

/* One shared page carries a request's path, data or result struct. */
#define FS_IPC_BUF_SIZE 4096u

/* Longest path accepted (absolute, resolved from the volume root). */
#define FS_PATH_MAX 1024u

/* Longest single FAT32 name, in bytes. */
#define FS_NAME_MAX 255u

/* Longest mount-point prefix (e.g. "/data", "/mnt/data"). */
#define FS_MOUNT_PATH_MAX 256u

/* Operations (low 16 bits of request words[0]). */
#define FS_OP_OPEN        1u
#define FS_OP_READ        2u
#define FS_OP_WRITE       3u
#define FS_OP_CLOSE       4u
#define FS_OP_READDIR     5u
#define FS_OP_STAT        6u
#define FS_OP_CREATE      7u
#define FS_OP_MKDIR       8u
#define FS_OP_UNLINK      9u
#define FS_OP_LSEEK      10u
#define FS_OP_FSTAT      11u
#define FS_OP_TRUNCATE   12u
#define FS_OP_DUP        13u
#define FS_OP_ADOPT      14u
#define FS_OP_MOUNT_INFO 15u
#define FS_OP_OPENAT     16u
#define FS_OP_UNLINKAT   17u
#define FS_OP_RENAMEAT   18u
#define FS_OP_SYNC       19u
#define FS_OP_PROBE_VOLUME 20u
#define FS_OP_OPEN_VOLUME  21u
#define FS_OP_CLOSE_VOLUME 22u
#define FS_OP_UNMOUNT      23u
#define FS_OP_LIST_VOLUMES 24u

/*
 * Volume selector for path-based operations (OPEN, STAT, CREATE, MKDIR,
 * UNLINK, TRUNCATE): words[3] carries the volume id, 0 selects the first
 * open volume.  A client pinned to one mount passes the id it got from
 * FS_OP_MOUNT_INFO or FS_OP_OPEN_VOLUME, so a request can never silently
 * address a sibling volume.
 */

/* Private protocol open flag requesting an MXFD read-only SHM token cap. */
#define FS_OPEN_WANT_TOKEN 0x10000000u

/* Flags for FS_OP_DUP / FS_OP_CLOSE. */
#define FS_DUP_FORK         (1u << 0)
#define FS_CLOSE_FORK_ABORT (1u << 0)

/* Flags returned by FS_OP_MOUNT_INFO (words[1]). */
#define FS_MOUNT_FLAG_MOUNTED (1u << 0)
#define FS_MOUNT_FLAG_RO      (1u << 1)

/* Node types, matching the kernel's MUPIX_S_IFREG / MUPIX_S_IFDIR. */
#define FS_S_IFREG 0u
#define FS_S_IFDIR 1u

/* Packing helpers for IPC v2 words[0..3]. */
static inline uint64_t fs_v2_pack_op(uint32_t op, uint32_t arg32)
{
    return (uint64_t)(op & 0xFFFFu) | ((uint64_t)arg32 << 32);
}

static inline uint64_t fs_v2_pack_lseek(uint32_t whence, int32_t offset)
{
    return (uint64_t)(FS_OP_LSEEK & 0xFFFFu) |
           ((uint64_t)(whence & 0xFFFFu) << 16) |
           ((uint64_t)(uint32_t)offset << 32);
}

static inline uint32_t fs_v2_req_op(uint64_t w0)
{
    return (uint32_t)(w0 & 0xFFFFu);
}

static inline uint32_t fs_v2_req_sub(uint64_t w0)
{
    return (uint32_t)((w0 >> 16) & 0xFFFFu);
}

static inline uint32_t fs_v2_req_hi(uint64_t w0)
{
    return (uint32_t)(w0 >> 32);
}

static inline uint64_t fs_v2_pack_pair(uint32_t lo, uint32_t hi)
{
    return (uint64_t)lo | ((uint64_t)hi << 32);
}

static inline uint32_t fs_v2_lo32(uint64_t w)
{
    return (uint32_t)(w & 0xFFFFFFFFu);
}

static inline uint32_t fs_v2_hi32(uint64_t w)
{
    return (uint32_t)(w >> 32);
}

/* stat(2)-style result (same fields as struct mupix_stat). */
typedef struct fs_stat {
    uint32_t ino;
    uint32_t type;
    uint32_t size;
    uint32_t mode;
    uint32_t nlink;
    uint32_t uid;
    uint32_t gid;
} fs_stat_t;

/* One directory entry (READDIR writes it into the shared page). */
typedef struct fs_dirent {
    uint32_t ino;
    uint32_t type;
    uint32_t size;
    uint32_t reserved;
    char name[FS_NAME_MAX + 1];
} fs_dirent_t;

/*
 * Immutable open-file token written by fssrv into a read-only 4 KiB SHM
 * capability returned on FS_OP_OPEN with FS_OPEN_WANT_TOKEN.
 */
typedef struct fs_fd_token {
    uint32_t magic;       /* FS_FD_TOKEN_MAGIC */
    uint32_t version;     /* FS_V2_VERSION */
    uint32_t server_gen;  /* fssrv instance generation */
    uint32_t vol_gen;     /* mounted volume/device generation */
    uint32_t file_id;     /* slot in fssrv open-file table */
    uint32_t file_gen;    /* slot reuse generation */
    uint32_t flags;       /* open flags (O_RDONLY/O_WRONLY/O_RDWR/O_APPEND) */
    uint32_t type;        /* FS_S_IFREG / FS_S_IFDIR */
    uint64_t secret;      /* 64-bit capability secret */
} fs_fd_token_t;

/*
 * Directory-relative operations (FS_OP_OPENAT / UNLINKAT / RENAMEAT).
 *
 * words[1..3] identify the directory like any other file request
 * (file_id/file_gen, vol_gen/server_gen, secret); the directory must be
 * open with FS_S_IFDIR.  The shared buffer carries the payload below:
 * only single-component names are accepted (no '/'), because the server
 * resolves them inside the directory's own cluster chain.
 */
typedef struct fs_at_req {
    uint32_t flags;    /* FS_OP_OPENAT: O_* open flags */
    uint32_t uid;      /* legacy declared uid: fssrv uses the peer credential */
    uint32_t pid;      /* caller's pid (open-file holder) */
    uint32_t old_len;  /* NUL-terminated old name length (rename/unlink) */
    uint32_t new_len;  /* NUL-terminated new name length (rename only) */
    uint32_t path_len; /* NUL-terminated path length (openat only) */
    char     data[];   /* old name [new name | openat path] */
} fs_at_req_t;

/*
 * FS_OP_SYNC (no buffer payload):
 *   words[1..3] = file token (file_id/file_gen, vol_id/server_gen, secret):
 *                 sync the volume that file lives on.
 *   words[1] = 0, words[2] = volume id, words[3] = 0:
 *                 sync that volume (0 = the first open one).
 * The FAT32 driver is write-through, so every data/FAT/directory byte has
 * already reached the block transport; SYNC finishes with BLOCK_V2_OP_FLUSH
 * and returns only after the device acknowledged it (0 or -errno).
 *
 * FS_OP_UNMOUNT (no buffer payload):
 *   words[1] = volume id (0 = the first open volume).
 * The volume stops accepting new OPENs at once.  With open file handles it
 * returns -EBUSY and words[1] of the reply is the handle count; the volume
 * stays readable/writable through the existing handles so they can drain.
 * A later UNMOUNT with no handles detaches it: the FAT32 mount and block
 * transport are released, every remaining handle is invalidated and OPEN
 * returns -ENODEV until the volume is opened again.
 *
 * FS_OP_LIST_VOLUMES (no file token):
 *   words[1] = maximum entries, words[2..3] = 0.
 *   The client SHM page receives uint32_t volume ids; the reply is
 *   [0, count, 0, 0].  The shutdown coordinator (init) enumerates every
 *   open volume this way before syncing and unmounting them.
 */

/* ------------------------------------------------------------------ */
/* Volume probe/open/close (plan 0.10-03 B5)                           */
/* ------------------------------------------------------------------ */
/*
 * FS_OP_PROBE_VOLUME and FS_OP_OPEN_VOLUME carry fs_volume_req_t in the
 * client's shared page; the server writes fs_volume_rep_t over it for a
 * PROBE (the page must be mapped writable).  @dev is a block service name
 * ("block", "block.vda") and @partition selects a window of it (0 = whole
 * device, 1..n = 1-based partition index).
 *
 * FS_OP_OPEN_VOLUME reply words: [status, volume_id, 0, 0].  The id goes
 * into the userfs mount data; a second open of the same dev/partition
 * shares the volume (refcount) and returns the same id.
 * FS_OP_CLOSE_VOLUME: words[1] = volume_id, no buffer; the last close
 * detaches the volume and invalidates its file handles.
 */
#define FS_VOL_DEV_MAX 64u

#define FS_VOL_F_READONLY (1u << 0) /* mount read-only */

#define FS_VOL_FS_NONE  0u
#define FS_VOL_FS_FAT32 1u

typedef struct fs_volume_req {
    uint32_t size;        /* sizeof(fs_volume_req_t) */
    uint32_t flags;       /* FS_VOL_F_* */
    uint32_t partition;   /* 0 = whole device, 1..n = partition index */
    uint32_t uid;         /* synthetic owner for the mounted volume */
    uint32_t gid;
    uint32_t fmask;       /* mode = 0777 & ~mask */
    uint32_t dmask;
    uint32_t mount_flags; /* MS_* recorded on the volume */
    char     dev[FS_VOL_DEV_MAX]; /* block service name */
} fs_volume_req_t;

typedef struct fs_volume_rep {
    uint32_t size;          /* sizeof(fs_volume_rep_t) */
    uint32_t fstype;        /* FS_VOL_FS_* */
    uint32_t volume_id;     /* FAT BS_VolID */
    uint32_t sector_size;
    uint32_t cluster_count;
    uint32_t root_cluster;
    uint32_t total_sectors;
    uint32_t partition;     /* echoed partition index */
    uint64_t part_start;
    uint64_t part_nsect;
    uint32_t disk_signature;
    uint32_t part_index;    /* MBR primary slot 1..4, GPT entry number */
    uint8_t  part_guid[16];
} fs_volume_rep_t;

/* "XXXX-XXXX" text of a FAT volume serial (high word first, lowercase). */
static inline void fs_volume_serial_text(uint32_t id, char out[10])
{
    static const char hex[] = "0123456789abcdef";

    for (int i = 0; i < 4; i++)
        out[i] = hex[(id >> (28 - i * 4)) & 0xFu];
    out[4] = '-';
    for (int i = 0; i < 4; i++)
        out[5 + i] = hex[(id >> (12 - i * 4)) & 0xFu];
    out[9] = '\0';
}

#endif /* FS_IPC_H */
