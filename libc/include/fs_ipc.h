/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libc/include/fs_ipc.h
#ifndef FS_IPC_H
#define FS_IPC_H

#include <stdint.h>

/*
 * Filesystem-server protocol (user/fssrv, user/fstest; sdk/ABI.md 6.8).
 *
 * EXPERIMENTAL: this is the first user-space filesystem stack and the
 * message layout may change without notice.
 *
 * fssrv is a normal user process that owns a FAT32 volume: it mounts the
 * disk behind the block server (/services/block) and serves VFS operations
 * to clients over one IPC endpoint.  The shell starts it like the console
 * and block servers; the server publishes its endpoint as /services/fs and
 * clients discover it with service_open("fs", ...) (fsclient.h does this).
 * The old fixed descriptor is gone: nothing is inherited.
 *
 * MESSAGE PAIR
 *   request  client -> server, send(ep, op, arg0, arg1, arg2, cap)
 *   reply    server -> client, send(ep, status, value0, value1, 0, -1)
 *
 * send/recv (not call/reply) are used because call() cannot carry a
 * capability.  The endpoint is a rendezvous: one request is served at a
 * time, so replies from several clients cannot interleave inside the
 * server (but clients sharing the endpoint must not run concurrently:
 * nothing tags a reply with its requester).
 *
 * BUFFER CONVENTION
 *   Paths, file data and result structs travel in ONE shared-memory page
 *   (FS_IPC_BUF_SIZE) that the client allocates once (shm_create), maps
 *   and reuses for every request.  The page handle is sent as the
 *   request's capability; the server maps it, uses it, unmaps it and
 *   closes its copy.  Layouts, all starting at offset 0 of the page:
 *
 *   OPEN/CREATE/MKDIR/UNLINK/STAT/TRUNCATE
 *       in:  the NUL-terminated path (arg0 = length including the NUL,
 *            at most FS_PATH_MAX)
 *       out: STAT overwrites the path with an fs_stat_t
 *   READ   in: none;  out: arg1 bytes of file data
 *   WRITE  in: arg1 bytes of file data
 *   READDIR out: one fs_dirent_t
 *   FSTAT  out: one fs_stat_t
 *
 *   The server cannot learn the object's size (no size query exists), so
 *   it trusts arg0/arg1: a client that lies can make the server write
 *   past its own mapping.  The fsclient library never does.
 *
 * ERRORS (reply status)
 *   A negative errno with Linux numbers, e.g. -ENOENT, -EEXIST, -EISDIR,
 *   -ENOTDIR, -EINVAL, -EBADF, -ENOSPC, -EIO, -ENODEV (no volume).
 */

/* One shared page carries a request's path, data or result struct. */
#define FS_IPC_BUF_SIZE 4096u

/* Longest path accepted (absolute, resolved from the volume root). */
#define FS_PATH_MAX 1024u

/* Longest single FAT32 name, in bytes. */
#define FS_NAME_MAX 255u

/* Operations (request word 0). */
#define FS_OP_OPEN     1
#define FS_OP_READ     2
#define FS_OP_WRITE    3
#define FS_OP_CLOSE    4
#define FS_OP_READDIR  5
#define FS_OP_STAT     6
#define FS_OP_CREATE   7
#define FS_OP_MKDIR    8
#define FS_OP_UNLINK   9
#define FS_OP_LSEEK   10
#define FS_OP_FSTAT   11
#define FS_OP_TRUNCATE 12

/* Request word indices. */
#define FS_REQ_OP   0
#define FS_REQ_ARG0 1
#define FS_REQ_ARG1 2
#define FS_REQ_ARG2 3

/* Reply word indices. */
#define FS_REP_STATUS 0
#define FS_REP_VALUE0 1
#define FS_REP_VALUE1 2
#define FS_REP_VALUE2 3

/* Node types, matching the kernel's MUPIX_S_IFREG / MUPIX_S_IFDIR. */
#define FS_S_IFREG 0u
#define FS_S_IFDIR 1u

/* stat(2)-style result (same five fields as struct mupix_stat). */
typedef struct fs_stat {
    uint32_t ino;
    uint32_t type;
    uint32_t size;
    uint32_t mode;
    uint32_t nlink;
} fs_stat_t;

/* One directory entry (READDIR writes it into the shared page). */
typedef struct fs_dirent {
    uint32_t ino;
    uint32_t type;
    uint32_t size;
    uint32_t reserved;
    char name[FS_NAME_MAX + 1];
} fs_dirent_t;

#endif /* FS_IPC_H */
