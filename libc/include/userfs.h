// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef MUPIX_USERFS_H
#define MUPIX_USERFS_H

#include <stdint.h>

/*
 * userfs wire protocol (task 02 V5): the kernel VFS provider in
 * kernel/fs/userfs.c talks to a user-space filesystem server over legacy
 * 4-word IPC.  Every request transfers ONE shared-memory page (the
 * "window") as a capability; the page carries a ufs_req_t header, the
 * request payload, and on return the ufs_rep_t header plus the reply
 * payload.  The server maps the page, processes the request, writes the
 * reply and unmaps it.
 *
 * Message words (request):  [UFS_MSG_REQ, volume_id, 0, 0]
 * Message words (reply):    [status,    data_len,  0, 0]
 *
 * The client credential snapshot travels inside the request header, so a
 * server can authorize with the same fields the kernel VFS used (the
 * kernel is the only sender and fills it from the calling process).
 *
 * All fields are 32-bit so the layout is identical on i386, amd64 and
 * riscv64.
 */

#define UFS_MAGIC     0x55465331u /* "UFS1" request window */
#define UFS_REP_MAGIC 0x55465231u /* "UFR1" reply */
#define UFS_VERSION   1u

#define UFS_WINDOW_SIZE 4096u

#define UFS_MSG_REQ 0x55534651u /* "USFQ" */

/* Longest path a userfs request carries. */
#define UFS_PATH_MAX 256u

/* Open flags: the kernel VFS_O_* bits are translated to POSIX O_* here. */
#define UFS_O_RDONLY 0x1u
#define UFS_O_WRONLY 0x2u
#define UFS_O_RDWR   (UFS_O_RDONLY | UFS_O_WRONLY)
#define UFS_O_CREAT  0x4u
#define UFS_O_TRUNC  0x8u
#define UFS_O_APPEND 0x10u

/* setattr change mask (matches the kernel VFS_ATTR_* values). */
#define UFS_ATTR_MODE 0x1u
#define UFS_ATTR_UID  0x2u
#define UFS_ATTR_GID  0x4u
#define UFS_ATTR_SIZE 0x8u

/* Node types (the kernel VFS_FILE / VFS_DIR values). */
#define UFS_TYPE_FILE 0u
#define UFS_TYPE_DIR  1u

/* Operations. */
#define UFS_OP_GETSEC    1u
#define UFS_OP_LOOKUP    2u
#define UFS_OP_CREATE    3u
#define UFS_OP_MKDIR     4u
#define UFS_OP_UNLINK    5u
#define UFS_OP_RMDIR     6u
#define UFS_OP_RENAME    7u
#define UFS_OP_LINK      8u
#define UFS_OP_OPEN      9u
#define UFS_OP_READ      10u
#define UFS_OP_WRITE     11u
#define UFS_OP_READDIR   12u
#define UFS_OP_STAT      13u
#define UFS_OP_SETATTR   14u
#define UFS_OP_ACL_GET   15u
#define UFS_OP_ACL_SET   16u
#define UFS_OP_ACL_DELETE 17u
#define UFS_OP_RELEASE   18u
#define UFS_OP_POLL      19u
#define UFS_OP_CTL       20u

/* Maximum ACL entries carried by UFS_ACL_GET/SET (kernel ACL_MAX_ENTRIES). */
#define UFS_ACL_MAX 32u

/* Credential snapshot carried by every request. */
typedef struct ufs_cred {
    uint32_t uid, euid, suid;
    uint32_t gid, egid, sgid;
    uint32_t ngroups;
    uint32_t groups[32];
    uint32_t cap_permitted_lo, cap_permitted_hi;
    uint32_t cap_effective_lo, cap_effective_hi;
    uint32_t cap_inheritable_lo, cap_inheritable_hi;
} ufs_cred_t;

/* Request header at the start of the window. */
typedef struct ufs_req {
    uint32_t magic;    /* UFS_MAGIC */
    uint32_t version;  /* UFS_VERSION */
    uint32_t op;       /* UFS_OP_* */
    uint32_t flags;    /* open flags / setattr mask / poll events */
    uint32_t volume_id;
    uint32_t mode;     /* create/mkdir mode or setattr mode */
    uint32_t uid;      /* setattr uid */
    uint32_t gid;      /* setattr gid */
    uint32_t path_off; /* payload offset of the first path */
    uint32_t path_len;
    uint32_t path2_off; /* rename new dir / link target path */
    uint32_t path2_len;
    uint32_t data_off; /* payload offset of data / ACL entries */
    uint32_t data_len;
    uint32_t file_id;  /* server open-file token */
    uint32_t cmd;      /* ctl command */
    uint32_t offset_lo;
    uint32_t offset_hi;
    ufs_cred_t cred;
} ufs_req_t;

/* Reply header written by the server at the start of the window. */
typedef struct ufs_rep {
    uint32_t magic;    /* UFS_REP_MAGIC */
    int32_t  status;   /* 0 or a negative errno */
    uint32_t data_len; /* reply payload length */
    uint32_t type;     /* node type / dirent type */
    uint32_t ino;
    uint32_t nlink;
    uint32_t mode;
    uint32_t size;
    uint32_t uid;
    uint32_t gid;
    uint32_t n_acl;    /* ACL entries in the payload */
    uint32_t file_id;  /* open result token */
    uint32_t flags;    /* poll revents */
    uint32_t reserved;
} ufs_rep_t;

/* Request payload starts after the header (both are 32-bit aligned). */
#define UFS_REQ_DATA_MAX (UFS_WINDOW_SIZE - sizeof(ufs_req_t))
#define UFS_REP_DATA_MAX (UFS_WINDOW_SIZE - sizeof(ufs_rep_t))

#endif /* MUPIX_USERFS_H */
