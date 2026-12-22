// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef _MUPIX_IPC_H
#define _MUPIX_IPC_H

#include <stdint.h>
#include <stddef.h>

#include <cred.h>

/*
 * MUPIX IPC v2 userland interface (syscalls 91..95, MUPIX 0.7-A).
 *
 * Rights (defined in <unistd.h>):
 *   ACCESS_IPC_CALL   - synchronous call/reply client right
 *   ACCESS_IPC_SEND   - one-way send right
 *   ACCESS_IPC_RECV   - receive right (server-only; refused by service_open)
 *   ACCESS_TRANSFER   - permission to transfer a capability over IPC v2
 *
 * All fields in mupix_ipc_msg_t are fixed-width with identical 64-byte layout
 * on i386, amd64 and riscv64.  On error all wrappers return -1 and set errno.
 */

#define IPC_V2_VERSION    2u
#define IPC_RIGHTS_SAME   0xFFFFFFFFu
#define IPC_FLAG_NONBLOCK (1u << 0)
#define IPC_FLAG_ABSTIME  (1u << 1)
#define IPC_FLAG_PEER     (1u << 2) /* recv only: pid plus a uid hint in deadline_ns */

typedef struct mupix_ipc_msg
{
    uint32_t size;        /* must equal sizeof(mupix_ipc_msg_t) == 64 */
    uint32_t version;     /* must equal IPC_V2_VERSION (2) */
    uint32_t flags;       /* IPC_FLAG_* */
    uint32_t proto;       /* protocol / version / opcode tag */
    int32_t  cap_fd;      /* capability fd in/out, or -1 for none */
    uint32_t cap_rights;  /* subset ACCESS_* mask or IPC_RIGHTS_SAME */
    uint64_t deadline_ns; /* monotonic timeout/deadline in ns (0 = infinite) */
    uint64_t words[4];    /* four fixed-width 64-bit payload words */
} mupix_ipc_msg_t;

_Static_assert(sizeof(mupix_ipc_msg_t) == 64,
               "mupix_ipc_msg_t ABI size must be 64 bytes");

/* Valid only on a successful receive requested with IPC_FLAG_PEER. */
static inline uint32_t ipc_peer_pid(const mupix_ipc_msg_t *msg)
{
    return (uint32_t)msg->deadline_ns;
}

/* Effective-uid HINT of the sender; use ipc_peer_cred() for authorization. */
static inline uint32_t ipc_peer_uid(const mupix_ipc_msg_t *msg)
{
    return (uint32_t)(msg->deadline_ns >> 32);
}

/*
 * Kernel-certified sender snapshot of the message this thread received
 * last (syscall 133).  Unlike the uid hint above it carries the full
 * immutable cred: real/effective/saved ids, groups and capability sets.
 * It is captured at send time, so a later setuid() in the sender does not
 * change it.  Returns 0, or -1 with errno (ENOENT when no message).
 */
int ipc_peer_cred(const mupix_ipc_msg_t *msg, cred_info_t *out);

/* Initialize a message envelope to valid IPC v2 defaults (no cap, no timeout). */
static inline void ipc_msg_init(mupix_ipc_msg_t *msg, uint32_t proto)
{
    msg->size = (uint32_t)sizeof(mupix_ipc_msg_t);
    msg->version = IPC_V2_VERSION;
    msg->flags = 0;
    msg->proto = proto;
    msg->cap_fd = -1;
    msg->cap_rights = IPC_RIGHTS_SAME;
    msg->deadline_ns = 0;
    msg->words[0] = 0;
    msg->words[1] = 0;
    msg->words[2] = 0;
    msg->words[3] = 0;
}

int ipc_send_v2(int ep_fd, const mupix_ipc_msg_t *msg);
int ipc_recv_v2(int ep_fd, mupix_ipc_msg_t *msg);
int ipc_call_v2(int ep_fd, mupix_ipc_msg_t *msg);
int ipc_reply_v2(const mupix_ipc_msg_t *msg);
int ipc_cancel(int tid);

#endif /* _MUPIX_IPC_H */
