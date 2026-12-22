// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libc/include/proc_ipc.h
#ifndef _PROC_IPC_H
#define _PROC_IPC_H

#include <stdint.h>
#define PROC_IPC_PROTO 0x50524301u

/*
 * Process-server protocol (user/procsrv; sdk/ABI.md section 6.10).
 *
 * procsrv is a normal user process that turns the kernel kill primitive
 * (83) into a service: process management is policy in ring 3, while the
 * scheduler mechanics stay in the kernel.
 *
 * Process INFORMATION is not part of this protocol any more: it is the
 * kernel's SYS_QUERY (libc/include/query.h, task 02 V6) with the caller's
 * own credential checked by the kernel.  Keeping a listing here would
 * only duplicate it with the server's credential instead of the client's.
 *
 * Init registers proc after readiness. Clients use IPC v2 CALL with
 * words {op, arg0, arg1, arg2}. The reply {status, value0, value1, 0} goes
 * only to the calling thread.
 *
 * OPERATIONS
 *   KILL      arg0 = pid, arg1 = signal (0/9/15).  Replies the kernel
 *             result: 0, or a negative errno (-ESRCH, -EPERM, -EINVAL).
 */

/* Operations (request word 0). */
#define PROC_OP_KILL 3

/* Request word indices. */
#define PROC_REQ_OP   0
#define PROC_REQ_ARG0 1
#define PROC_REQ_ARG1 2
#define PROC_REQ_ARG2 3

/* Reply word indices. */
#define PROC_REP_STATUS 0
#define PROC_REP_VALUE0 1
#define PROC_REP_VALUE1 2

/* ------------------------------------------------------------------ */
/* Client library (libc/src/procclient.c)                             */
/* ------------------------------------------------------------------ */

/* One client connection: the server endpoint. */
typedef struct proc_client {
    int ep;
} proc_client_t;

int proc_client_init(proc_client_t *client, int ep);
void proc_client_destroy(proc_client_t *client);

/* Return 0 or -1 with errno set from the reply status. */
int proc_client_kill(proc_client_t *client, int pid, int sig);

/*
 * The same operation on the process service discovered by name, for
 * programs that do not manage a client of their own.  proc_ipc_available()
 * caches a live endpoint. After server death the next operation can
 * discover a new generation.
 */
int proc_ipc_available(void);
int proc_kill_client(int pid, int sig);

#endif /* _PROC_IPC_H */
