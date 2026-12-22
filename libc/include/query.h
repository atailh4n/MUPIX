// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef MUPIX_QUERY_H
#define MUPIX_QUERY_H

#include <stddef.h>
#include <stdint.h>

#include <cred.h>
#include <mount.h>

/*
 * Information-class syscall (task 02 §3.4): one call, one class.
 *
 *   int sys_query(int32_t target, unsigned int class, void *buf, size_t len)
 *
 * It returns the number of bytes written on success or a NEGATIVE errno.
 * Unlike every other libc wrapper it does NOT set errno and does not
 * return -1: callers test the result for < 0 (documented deliberate
 * exception to README G5).  The syscall is a kernel primitive, not a
 * service, so the kernel's negative-errno result is passed through
 * unchanged instead of being folded into the -1 + errno convention.
 *
 * Records are fixed-width, explicitly padded, 8-byte aligned and carry
 * no pointers.  char[N] fields are NUL-terminated and truncated when the
 * source does not fit.  The caller's buffer should itself be 8-byte
 * aligned (for example `_Alignas(8) uint8_t buf[N]`) so every record is
 * naturally aligned; the list header is 16 bytes and keeps that property
 * for the records that follow it.  List classes start with query_list_hdr_t:
 * the caller sets @index (0 on the first call) and advances it by the
 * returned @count until index >= total.  Each call is one snapshot;
 * records carry their own identity, and nothing is atomic across calls.
 *
 * There is no /proc: this header is the whole process and system
 * information ABI.
 */

/* Special targets. */
#define SYS_QUERY_SELF (-1) /* the calling process */
#define SYS_QUERY_ALL  0   /* every process the caller may see / system */

/* Information classes (stable ABI numbers). */
#define QUERY_PROC_BASIC    1u
#define QUERY_PROC_CRED     2u
#define QUERY_PROC_VM       3u
#define QUERY_PROC_HANDLES  4u
#define QUERY_THREAD_BASIC  5u
#define QUERY_ENDPOINT_LIST 6u
#define QUERY_MOUNT_LIST    7u
#define QUERY_SYS_MEM       8u
#define QUERY_SYS_UPTIME    9u

/* Largest buffer a query accepts. */
#define QUERY_MAX_LEN (64u * 1024u)

/* Width of the fixed name fields in the records. */
#define QUERY_COMM_MAX 16u
#define QUERY_TYPE_MAX 16u

/* Scheduler states (kernel task_state_t, stable ABI values). */
#define QUERY_STATE_RUNNING 0u
#define QUERY_STATE_READY   1u
#define QUERY_STATE_BLOCKED 2u
#define QUERY_STATE_ZOMBIE  3u
#define QUERY_STATE_STOPPED 4u

/* PROC_HANDLES flags: descriptor status bits of the handle's fd, if any. */
#define QUERY_HANDLE_FD_CLOEXEC  (1u << 0)
#define QUERY_HANDLE_FD_NONBLOCK (1u << 1)

/* Header of every list class: caller sets index, kernel fills the rest. */
typedef struct query_list_hdr {
    uint32_t total;    /* out: matching records in the snapshot */
    uint32_t index;    /* in: first requested record */
    uint32_t count;    /* out: records written by this call */
    uint32_t reserved; /* 0 */
} query_list_hdr_t;

/*
 * PROC_BASIC (list): one row per process, not per thread.
 *
 * @state merges the thread group: a process that has exited (has_exited
 * or group_exit) is QUERY_STATE_ZOMBIE, otherwise it is the leader
 * thread's state.  @start_seq is the monotonic process creation counter
 * that tells a reused PID from the original process.  @sid is 0 until
 * sessions exist; @pgid is the process group.
 */
typedef struct query_proc_basic {
    int32_t  pid;
    int32_t  ppid;
    int32_t  pgid;
    int32_t  sid;
    uint32_t state;
    uint32_t start_seq;
    char     comm[QUERY_COMM_MAX];
} query_proc_basic_t; /* 40 bytes */

/* PROC_CRED (single): the Auth-A credential snapshot of one process. */
typedef struct query_proc_cred {
    uint32_t uid;
    uint32_t euid;
    uint32_t suid;
    uint32_t gid;
    uint32_t egid;
    uint32_t sgid;
    uint32_t ngroups;
    uint32_t groups[NGROUPS_MAX];
    /* Explicit padding: the capability sets stay 8-aligned. */
    uint32_t reserved;
    uint64_t cap_permitted;
    uint64_t cap_effective;
    uint64_t cap_inheritable;
} query_proc_cred_t; /* 184 bytes */

/*
 * PROC_VM (single): address-space summary.  @vm_bytes is the sum of the
 * VMA ranges, @rss_bytes the resident pages walked from the target's own
 * page directory, @brk the current program break and @stack_base the start
 * of the stack VMA (0 when there is none).
 */
typedef struct query_proc_vm {
    uint64_t vm_bytes;
    uint64_t rss_bytes;
    uint32_t vma_count;
    uint32_t reserved;
    uint64_t brk;
    uint64_t stack_base;
} query_proc_vm_t; /* 40 bytes */

/*
 * PROC_HANDLES (list): handle metadata only, never object contents.
 *
 * @handle_id is the (slot, generation) handle value, @granted_access the
 * rights computed at open, @flags the QUERY_HANDLE_FD_* bits (0 when the
 * handle is not installed as a descriptor) and @type the object type name.
 */
typedef struct query_proc_handle {
    uint32_t handle_id;
    uint32_t granted_access;
    uint32_t flags;
    char     type[QUERY_TYPE_MAX];
    uint32_t reserved;
} query_proc_handle_t; /* 32 bytes */

/* THREAD_BASIC (list): one row per thread. */
typedef struct query_thread_basic {
    int32_t  tid;
    int32_t  pid;
    uint32_t state;
    uint32_t priority;
    int32_t  cpu;        /* 0-based CPU index, -1 when not on a CPU */
    uint32_t reserved;
    char     comm[QUERY_COMM_MAX];
} query_thread_basic_t; /* 40 bytes */

/* ENDPOINT_LIST (list): endpoint metadata; needs CAP_DAC_READ_SEARCH. */
typedef struct query_endpoint_info {
    uint32_t endpoint_id; /* monotonic, unique while the system runs */
    int32_t  owner_pid;   /* process that created it */
    uint32_t mode;        /* permission bits for other credentials */
    char     type[QUERY_TYPE_MAX];
    uint32_t reserved;
} query_endpoint_info_t; /* 32 bytes */

/* MOUNT_LIST (list): one row per mount visible from the caller's root. */
typedef struct query_mount_info {
    uint32_t id;       /* mount id (st_dev) */
    uint32_t flags;    /* effective MS_* flags */
    char fstype[16];
    char source[64];
    char target[VFS_PATH_MAX]; /* mount point relative to the caller root */
} query_mount_info_t; /* 344 bytes */

/* SYS_MEM (single): physical frame accounting. */
typedef struct query_sys_mem {
    uint64_t total_bytes;
    uint64_t free_bytes;
    uint64_t used_bytes;
    uint64_t unmanaged_bytes;
    uint64_t page_size;
} query_sys_mem_t; /* 40 bytes */

/* SYS_UPTIME (single): monotonic time and the wall clock captured at boot. */
typedef struct query_sys_uptime {
    uint64_t uptime_ns;
    uint64_t boot_realtime_ns;
} query_sys_uptime_t; /* 16 bytes */

/*
 * Raw syscall wrapper (libc/src/unistd.c): returns bytes or a negative
 * errno, never sets errno.
 */
int sys_query(int32_t target, unsigned int class, void *buf, size_t len);

#endif /* MUPIX_QUERY_H */
