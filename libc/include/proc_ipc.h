/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libc/include/proc_ipc.h
#ifndef _PROC_IPC_H
#define _PROC_IPC_H

#include <stdint.h>

/*
 * Process-server protocol (user/procsrv; sdk/ABI.md section 6.10).
 *
 * procsrv is a normal user process that turns the kernel's process
 * primitives (kill 83, proc_list 84) into a service: process management
 * is policy in ring 3, while the scheduler mechanics stay in the kernel.
 * The shell starts it like the console/block/fs servers; the server
 * publishes its endpoint as /services/proc and clients discover it with
 * service_open("proc", ...) (procclient.c does this).  Nothing is
 * inherited from the shell.
 *
 * MESSAGE PAIR
 *   request  client -> server, send(ep, op, arg0, arg1, arg2, cap)
 *   reply    server -> client, send(ep, status, value0, value1, 0, -1)
 *
 * send/recv (not call/reply) are used because PROCLIST carries a shared
 * page as a capability and call() cannot transfer one.  The endpoint is a
 * rendezvous, so one request is served at a time.
 *
 * OPERATIONS
 *   PROCLIST  arg0 = capacity in rows.  The capability names a shared
 *             page; the server fills it with an array of mupix_proc_info
 *             and replies value0 = number of rows (status 0).  The page
 *             must be at least capacity * sizeof(mupix_proc_info).
 *   PROCINFO  arg0 = pid.  Replies value0 = scheduler state of the first
 *             matching thread, value1 = the process's uid, or -ESRCH.
 *             (comm and tid come from PROCLIST: the reply has two words.)
 *   KILL      arg0 = pid, arg1 = signal (0/9/15).  Replies the kernel
 *             result: 0, or a negative errno (-ESRCH, -EPERM, -EINVAL).
 *
 * The server runs with the credentials it was started with (root in a
 * normal boot), so it acts as a trusted policy process: the kernel's
 * permission check (caller uid == target uid, or root) applies to the
 * server, not to the client that asked it.  Passing client credentials
 * through IPC is future work; a client can always use the kernel
 * primitives directly, where its own uid is checked.
 */
/* One shared page carries the PROCLIST array. */
#define PROC_IPC_BUF_SIZE 4096u

/* Operations (request word 0). */
#define PROC_OP_LIST 1
#define PROC_OP_INFO 2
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

/*
 * One row per THREAD, exactly like ps and the kernel's proc_list: the
 * layout is ABI and mirrors kernel/include/kernel/sched.h (32 bytes on
 * both architectures: four 4-byte fields and a 16-byte name).
 */
typedef struct mupix_proc_info {
    int pid;      /* thread-group id (the process) */
    int tid;      /* thread id (== pid for the leader) */
    uint32_t uid; /* effective uid owning the process */
    uint32_t state;
    char comm[16]; /* executable basename, NUL-terminated */
} mupix_proc_info_t;

/* Largest array one page holds; PROCLIST capacities above it are capped. */
#define PROC_IPC_MAX_ENTRIES ((int)(PROC_IPC_BUF_SIZE / sizeof(mupix_proc_info_t)))

/*
 * Scheduler states, mirroring the kernel's task_state_t enum.  Only used
 * for display; the values are the kernel's ABI.
 */
#define PROC_STATE_RUNNING 0
#define PROC_STATE_READY   1
#define PROC_STATE_BLOCKED 2
#define PROC_STATE_ZOMBIE  3

/* ------------------------------------------------------------------ */
/* Client library (libc/src/procclient.c)                             */
/* ------------------------------------------------------------------ */

/*
 * One client connection: the server endpoint plus the shared page used by
 * PROCLIST.  init creates and maps the page; destroy releases both.
 */
typedef struct proc_client {
    int ep;
    int buf_fd;
    void *page;
} proc_client_t;

int proc_client_init(proc_client_t *client, int ep);
void proc_client_destroy(proc_client_t *client);

/* Return the row count/0, or -1 with errno set from the reply status. */
int proc_client_list(proc_client_t *client, mupix_proc_info_t *out, int max);
int proc_client_info(proc_client_t *client, int pid, uint32_t *state,
                     uint32_t *uid);
int proc_client_kill(proc_client_t *client, int pid, int sig);

/*
 * The same operations on the process service discovered by name, for
 * programs that do not manage a client of their own.  proc_ipc_available()
 * opens /services/proc once and caches the descriptor for the process
 * lifetime; a request can still fail and the caller falls back to the kernel
 * syscall.
 */
int proc_ipc_available(void);
int proc_list_client(mupix_proc_info_t *out, int max);
int proc_info_client(int pid, uint32_t *state, uint32_t *uid);
int proc_kill_client(int pid, int sig);

#endif /* _PROC_IPC_H */
