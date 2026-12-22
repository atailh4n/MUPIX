// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef MUPIX_DEVFS_H
#define MUPIX_DEVFS_H

#include <stdint.h>

/*
 * /dev wire protocol (task 02 V7).
 *
 * The kernel VFS provider in kernel/fs/devfs.c serves /dev.  Built-in
 * nodes (null, zero, full, random, urandom, console) live in the kernel;
 * a service registers a dynamic node with dev_register() and receives
 * the device operations on the endpoint it registered.
 *
 * Every request transfers ONE shared-memory page (the "window") as a
 * capability over legacy 4-word IPC.  The page carries a devfs_req_t
 * header, the request payload, and on return the devfs_rep_t header plus
 * the reply payload.  The server maps the page, processes the request,
 * writes the reply and unmaps it.
 *
 * Message words (request):  [DEVFS_MSG_REQ, node rdev, 0, 0]
 * Message words (reply):    [status, data_len, 0, 0]
 *
 * The client credential snapshot travels inside the request header so a
 * server can authorize with the same fields the kernel VFS used.
 *
 * All fields are fixed-width and 8-byte aligned so the layout is
 * identical on i386, amd64 and riscv64.
 */

#define DEVFS_MAGIC     0x44454631u /* "DEF1" request window */
#define DEVFS_REP_MAGIC 0x44455231u /* "DER1" reply */
#define DEVFS_VERSION   1u

/* The window size the kernel provider creates for every request. */
#define DEVFS_WINDOW_SIZE 4096u

/* First message word of a /dev request. */
#define DEVFS_MSG_REQ 0x44465131u /* "DFQ1" */

/* Node kinds (the kernel VFS_CHR / VFS_BLK values). */
#define DEVFS_TYPE_CHR 2u
#define DEVFS_TYPE_BLK 3u

/* Operations. */
#define DEVFS_OP_OPEN  1u
#define DEVFS_OP_READ  2u
#define DEVFS_OP_WRITE 3u
#define DEVFS_OP_CTL   4u
#define DEVFS_OP_POLL  5u
#define DEVFS_OP_CLOSE 6u

/* Open flags: the kernel VFS_O_* bits. */
#define DEVFS_O_RDONLY 0x1u
#define DEVFS_O_WRONLY 0x2u
#define DEVFS_O_RDWR   (DEVFS_O_RDONLY | DEVFS_O_WRONLY)
#define DEVFS_O_CREAT  0x4u
#define DEVFS_O_TRUNC  0x8u
#define DEVFS_O_APPEND 0x10u

/* Credential snapshot carried by every request. */
typedef struct devfs_cred {
    uint32_t uid, euid, suid;
    uint32_t gid, egid, sgid;
    uint32_t ngroups;
    uint32_t groups[32];
    uint32_t cap_permitted_lo, cap_permitted_hi;
    uint32_t cap_effective_lo, cap_effective_hi;
    uint32_t cap_inheritable_lo, cap_inheritable_hi;
} devfs_cred_t;

/* Request header at the start of the window. */
typedef struct devfs_req {
    uint32_t magic;     /* DEVFS_MAGIC */
    uint32_t version;   /* DEVFS_VERSION */
    uint32_t op;        /* DEVFS_OP_* */
    uint32_t flags;     /* open flags / poll events */
    uint32_t token;     /* server open-file token (0 for OPEN) */
    uint32_t data_len;  /* payload length (WRITE/CTL) */
    uint32_t cmd;       /* ctl command */
    uint32_t data_cap;  /* READ: destination capacity; else == data_len */
    uint64_t offset;    /* read/write offset */
    devfs_cred_t cred;
} devfs_req_t;

/* Reply header written by the server at the start of the window. */
typedef struct devfs_rep {
    uint32_t magic;     /* DEVFS_REP_MAGIC */
    int32_t  status;    /* 0 or a negative errno */
    uint32_t data_len;  /* reply payload length */
    uint32_t flags;     /* poll revents */
    uint32_t token;     /* open result token */
    uint32_t reserved[3];
} devfs_rep_t;

/* Payload starts after the header (both are 8-byte aligned). */
#define DEVFS_REQ_DATA_MAX (DEVFS_WINDOW_SIZE - sizeof(devfs_req_t))
#define DEVFS_REP_DATA_MAX (DEVFS_WINDOW_SIZE - sizeof(devfs_rep_t))

/* Node registration descriptor (SYS_DEV_REGISTER). */
typedef struct mupix_dev_sec {
    uint32_t uid;
    uint32_t gid;
    uint32_t mode; /* permission bits only, at most 0777 */
} mupix_dev_sec_t;

/*
 * dev_register - Publish a dynamic /dev node backed by @ep
 *
 * @type is DEVFS_TYPE_CHR or DEVFS_TYPE_BLK; @sec supplies the node's
 * owner, group and permission bits (mode & ~0777 is -EINVAL).  Registering
 * needs write+search on /dev; a uid other than the caller's effective uid
 * or a gid outside its effective/supplementary groups needs CAP_CHOWN.
 * Returns 0 or -1 with errno set.
 */
int dev_register(const char *name, int ep, uint32_t type,
                 const mupix_dev_sec_t *sec);

/*
 * dev_unregister - Remove a dynamic /dev node
 *
 * Needs write+search on /dev and the sticky rule: the node owner or
 * CAP_FOWNER.  Built-in nodes are -EPERM.  Returns 0 or -1 with errno.
 */
int dev_unregister(const char *name);

/*
 * Server-side dispatch: handle one /dev request delivered in @window_fd.
 *
 * Maps the window, validates the request, calls the matching operation of
 * @ops and writes the reply.  The caller replies to the IPC message with
 * the returned status.  Returns 0 or a negative errno.
 */
typedef struct devfs_server_ops {
    /* OPEN: allocate a server token for the new open file. */
    int (*open)(void *ctx, const devfs_req_t *req, uint32_t *token);
    /* READ: fill @buf with at most @len bytes at @off. */
    int (*read)(void *ctx, uint32_t token, uint64_t off, void *buf,
                uint32_t len, uint32_t *done);
    /* WRITE: consume at most @len bytes at @off. */
    int (*write)(void *ctx, uint32_t token, uint64_t off, const void *buf,
                 uint32_t len, uint32_t *done);
    /* CTL: @arg is @len bytes in the window, in place. */
    int (*ctl)(void *ctx, uint32_t token, uint32_t cmd, void *arg,
               uint32_t len, uint32_t *out_len);
    /* POLL: report ready events. */
    int (*poll)(void *ctx, uint32_t token, uint16_t events,
                uint16_t *revents);
    /* CLOSE: release the server token. */
    int (*close)(void *ctx, uint32_t token);
} devfs_server_ops_t;

int devfs_server_handle(int window_fd, const devfs_server_ops_t *ops,
                        void *ctx);

#endif /* MUPIX_DEVFS_H */
