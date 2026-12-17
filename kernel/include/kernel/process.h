/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_PROCESS_H
#define KERNEL_PROCESS_H

#include <stddef.h>
#include <stdint.h>

#include <kernel/fd.h>
#include <kernel/types.h>
#include <kernel/vfs.h>
#include <arch/spinlock.h>

#if defined(__i386__)
#include <arch/gdt.h>
#include <arch/tls.h>
#endif

/*
 * Command name length (including the NUL), Linux's TASK_COMM_LEN.  The
 * name is shared by every thread of the process: a thread row in ps
 * shows the same comm as its leader.
 */
#define PROCESS_COMM_LEN 16

/*
 * Process: the shared state of one address space.
 *
 * A process owns everything that POSIX shares between the threads of a
 * thread group: the page directory (address space), the object handle
 * table and descriptor table, the descriptor status bits, the VMA list,
 * the brk/mmap bookkeeping, credentials and the working directory.
 *
 * A thread (sched_task_t, kernel/include/kernel/sched.h) owns only the
 * CPU state: its tid, the kernel stack, the saved user registers, the FPU
 * context and the scheduling links.  Every thread points at exactly one
 * process through @proc.
 *
 * LIFETIME / REFCOUNT
 *
 *   refcount = number of threads that have not exited yet + 1
 *
 * The "+1" is the process identity reference: it keeps the process (and
 * its zombie leader task) alive after the last thread exits so that the
 * parent's wait() can still collect the exit status.  The parent reaps
 * the leader, which drops that last reference and frees the process.
 *
 *   process_create()      refcount = 1 (the creating thread)
 *   process_attach_thread refcount++ (a new thread joined)
 *   thread exit           refcount-- (process_detach_thread)
 *   wait() reap           refcount-- (the identity reference)
 *
 * @thread_count counts threads that have not exited yet; when it reaches
 * zero the process is dead (@has_exited) and the leader task is
 * waitable.  A thread that is force-retired by exit_group() is detached
 * immediately, so the count can reach zero while its task is still being
 * switched out; the reaper additionally waits for on_cpu == 0.
 *
 * OWNERSHIP OF THE ADDRESS SPACE
 *
 * The process owns page_dir, objects, fd_map, fd flags, vmas, brk/mmap
 * state, uid/gid and cwd.  They are created by process_create/fork, kept
 * across exec, and released only by process_free() (from the reap path),
 * never by an individual thread exit.  exec therefore replaces the whole
 * process state: it first de-threads (kills every other thread).
 */
typedef struct process
{
    /* ---- identity / lifetime ---- */
    uint32_t pid;          /* thread-group id: the leader's tid */
    uint32_t leader_tid;   /* tid of the thread that represents us */
    uint32_t parent_pid;   /* parent process's pid (0 = kernel) */
    int exit_status;       /* status reported to wait() */
    uint8_t group_exit;    /* exit_group() was called */
    uint8_t has_exited;    /* no live thread left: waitable */
    uint32_t refcount;     /* atomic: threads + identity reference */
    uint32_t thread_count; /* atomic: threads that have not exited */
    char comm[PROCESS_COMM_LEN]; /* executable basename (ps), NUL-terminated */

    /* ---- shared address-space state (moved from sched_task_t) ---- */
    phys_addr_t page_dir;

    spinlock_t fd_lock;   /* protects objects, fd_map, fd_cloexec, fd_nonblock */
    struct object_handle_table *objects;
    handle_t fd_map[FD_MAX];
    uint64_t fd_cloexec;
    uint64_t fd_nonblock;

    uint32_t uid;
    uint32_t gid;
    spinlock_t cwd_lock;  /* protects cwd */
    char cwd[VFS_PATH_MAX];

    spinlock_t mm_lock;   /* protects vmas, brk_*, mmap_*, user page tables */
    struct vma *vmas;
    uintptr_t brk_start;
    uintptr_t brk_current;
    uintptr_t brk_limit;
    uintptr_t mmap_hint;
    uintptr_t mmap_top;

#if defined(__i386__)
    /*
     * i386 per-process LDT (arch/i386/kernel/tls.c): entries 0..2 are the
     * null/code/data descriptors, 3.. are TLS slots shared by the threads
     * of this process.  ldt_lock serializes writes, ldt_tls_refs counts the
     * threads using each TLS slot and ldt_generation changes on every
     * modification so a CPU's cached LLDT state can be invalidated.
     */
    struct gdt_entry ldt[LDT_ENTRY_COUNT];
    spinlock_t ldt_lock;
    uint8_t ldt_tls_refs[LDT_TLS_COUNT];
    uint32_t ldt_generation;
#endif
} process_t;

/*
 * Copy the executable basename of @path into @comm, truncated to
 * PROCESS_COMM_LEN - 1 bytes and always NUL-terminated.  Pure (no kernel
 * state), so the host test suite compiles it directly from this header.
 */
static inline void process_comm_from_path(char comm[PROCESS_COMM_LEN],
                                          const char *path)
{
    const char *base = path;
    size_t n = 0;

    if (!comm)
        return;
    for (size_t i = 0; i < PROCESS_COMM_LEN; i++)
        comm[i] = '\0';
    if (!path || !*path)
        return;

    for (const char *p = path; *p; p++)
    {
        if (*p == '/')
            base = p + 1;
    }
    while (base[n] && n < PROCESS_COMM_LEN - 1)
    {
        comm[n] = base[n];
        n++;
    }
    comm[n] = '\0';
}

/*
 * Create the process for a kernel-only task (idle tasks, boot helpers):
 * no address space (page_dir == 0 is the kernel directory), no handle
 * table, cwd "/", root credentials.
 */
process_t *process_create(uint32_t pid);

/*
 * Clone @parent's shared state into a new process @pid (fork-like clone):
 * the address space is eagerly copied, the handle table duplicated, the
 * VMA list cloned and the descriptor table, brk state, credentials and
 * cwd copied.  Returns NULL on failure (nothing leaks).
 */
process_t *process_fork(process_t *parent, uint32_t pid);

/* A new thread joined @proc (CLONE_THREAD): refcount and thread count. */
void process_attach_thread(process_t *proc);

/*
 * A thread of @proc exited.  Returns 1 when it was the last one (the
 * process is now has_exited).  Drops the thread's reference.
 */
int process_detach_thread(process_t *proc);

void process_reference(process_t *proc);

/* Drop one reference; frees the process at zero. */
void process_dereference(process_t *proc);

/*
 * Release the address space, handle table and descriptor state and free
 * the descriptor.  Only the reap path calls this (through dereference).
 */
void process_free(process_t *proc);

/* The running thread's process, or NULL. */
process_t *current_proc(void);

/* ------------------------------------------------------------------ */
/* clone(2) flag vocabulary                                            */
/* ------------------------------------------------------------------ */

/*
 * The subset understood by the MUPIX clone syscall.  Values are Linux's.
 * Without CLONE_THREAD the call is fork-like: a new process with a
 * private copy of the address space and descriptor table, even when
 * CLONE_VM/FS/FILES are named (documented deviation: TH1 has one
 * address space per process, so sharing them across processes is not
 * expressible).  CLONE_SYSVSEM is accepted and ignored (there are no
 * SysV semaphores) and CLONE_DETACHED is accepted and ignored (see its
 * definition below).  The low byte is the termination signal: only
 * SIGCHLD is accepted (signals are not implemented).
 */
#define CLONE_VM             0x00000100u
#define CLONE_FS             0x00000200u
#define CLONE_FILES          0x00000400u
#define CLONE_SIGHAND        0x00000800u
#define CLONE_THREAD         0x00010000u
#define CLONE_SYSVSEM        0x00040000u
#define CLONE_SETTLS         0x00080000u
#define CLONE_PARENT_SETTID  0x00100000u
#define CLONE_CHILD_SETTID   0x01000000u
#define CLONE_CHILD_CLEARTID 0x00200000u
/*
 * Accepted and ignored, like Linux does today.  musl's pthread_create
 * still passes it; the kernel already treats a thread as detached from
 * the parent's wait() (threads are joined through their tid word, not
 * waited for), so the flag has nothing left to change.
 */
#define CLONE_DETACHED       0x00400000u

#define CLONE_SIGCHLD        0x00000011u
#define CLONE_SIGNAL_MASK    0x000000FFu
#define CLONE_SUPPORTED_MASK                                                   \
    (CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD |         \
     CLONE_SYSVSEM | CLONE_SETTLS | CLONE_PARENT_SETTID |                       \
     CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID | CLONE_DETACHED)

/*
 * Pure flag validation (shared by the syscall and the host test).
 * Returns 0 when @flags is a supported combination, -1 otherwise.
 *
 * Rules:
 *   - only the supported bits above and SIGCHLD in the signal byte;
 *   - CLONE_SIGHAND requires CLONE_VM (Linux);
 *   - CLONE_THREAD requires VM|FS|FILES|SIGHAND (Linux) and forbids a
 *     termination signal.
 */
static inline int process_clone_flags_ok(uint32_t flags)
{
    const uint32_t sig = flags & CLONE_SIGNAL_MASK;
    const uint32_t bits = flags & ~CLONE_SIGNAL_MASK;
    const uint32_t thread_bits =
        CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND;

    if (bits & ~CLONE_SUPPORTED_MASK)
        return -1;
    if (sig != 0 && sig != CLONE_SIGCHLD)
        return -1;
    if ((bits & CLONE_SIGHAND) && !(bits & CLONE_VM))
        return -1;
    if ((bits & CLONE_THREAD) && (bits & thread_bits) != thread_bits)
        return -1;
    if ((bits & CLONE_THREAD) && sig != 0)
        return -1;

    return 0;
}

#endif /* KERNEL_PROCESS_H */
