// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/process.h>

#include <cred.h>
#include <kernel/kmalloc.h>
#include <kernel/object.h>
#include <kernel/sched.h>
#include <kernel/shmem.h>
#include <kernel/vma.h>

#include <arch/paging.h>
#include <arch/tls.h>

#include <string.h>

/*
 * Process objects (kernel/include/kernel/process.h).
 *
 * The process owns the shared half of a task: address space, handle and
 * descriptor tables, credentials, cwd and VMA/brk bookkeeping.  Threads
 * (sched_task_t) reference it; the scheduler owns the thread lifecycle
 * and calls process_attach_thread/process_detach_thread around it.
 *
 * LOCKING: the shared fields are only touched by a thread of the process
 * (the same rule the old per-task fields had: one address space has one
 * running thread at a time per field), or after the process has stopped
 * (fork clones the parent while it runs the syscall, reap releases the
 * zombie).  refcount/thread_count are atomics because clone/exit touch
 * them from different threads.
 */

/* Monotonic process creation counter; PROC_BASIC.start_seq is a snapshot. */
static uint32_t next_start_seq = 1;

static void process_init_common(process_t *p, uint32_t pid)
{
    memset(p, 0, sizeof(*p));
    p->pid = pid;
    p->leader_tid = pid;
    p->start_seq = __atomic_add_fetch(&next_start_seq, 1, __ATOMIC_RELAXED);
    p->refcount = 2;     /* the creating thread + the process identity */
    p->thread_count = 1;
    p->page_dir = 0;    /* kernel address space */
    p->pgid = (int32_t)pid; /* PID 1 is its own group; fork overrides */
    signal_actions_init(p->sig_actions);
    strcpy(p->cwd, "/");
    /* Start in the current namespace; fork inherits the parent's tree. */
    p->root = vfs_root_get();
    /*
     * Default for kernel threads (idle tasks override it with idle<N>);
     * exec replaces it with the executable's basename.
     */
    strcpy(p->comm, "kthread");

    /* Per-process LDT (i386): base entries, no TLS yet. */
    arch_process_init_tls(p);
}

process_t *process_create(uint32_t pid)
{
    process_t *p = (process_t *)kmalloc(sizeof(*p));

    if (!p)
        return NULL;

    process_init_common(p, pid);

    /*
     * The boot identity: uid/gid 0, no supplementary groups.  PID 1 is the
     * only process with a full capability set (K7: P = E = every capability
     * Auth-A defines, I = empty); everyone else starts empty and receives
     * capabilities through a token (A9/A10).
     */
    p->cred = cred_alloc_initial();
    if (!p->cred)
    {
        kfree(p);
        return NULL;
    }
    if (pid == SCHED_INIT_PID)
    {
        /*
         * I = P for init: the first exec into /init goes through the normal
         * exec transition (amd64/riscv64), and P' = P n I would otherwise
         * strip the boot credential before init's first instruction.  init
         * narrows its own inheritable set as policy requires; nothing here
         * exceeds the K7 permitted set.
         */
        cred_set_caps(p->cred, CAP_ALL_AUTH_A, CAP_ALL_AUTH_A,
                      CAP_ALL_AUTH_A);
    }
    return p;
}

process_t *process_fork(process_t *parent, uint32_t pid)
{
    process_t *child = (process_t *)kmalloc(sizeof(*child));

    if (!child)
        return NULL;

    process_init_common(child, pid);

    /*
     * fork/clone share the credential reference (Auth-A K3): a credential
     * change in either process is copy-on-write, never visible in the
     * other.  A parentless fork (boot helper) starts from the boot
     * identity.
     */
    child->cred = parent ? cred_get(parent->cred) : cred_alloc_initial();
    if (!child->cred)
    {
        kfree(child);
        return NULL;
    }

    if (!parent)
        return child;

    child->parent_pid = parent->pid;
    child->pgid = parent->pgid;

    /*
     * Signals across fork (S7): dispositions are inherited, pending
     * signals are not.  Stop observations start clean in the child.
     */
    signal_actions_copy(child->sig_actions, parent->sig_actions);
    signal_pending_reset(&child->sig_pending);

    {
        uint32_t cwd_flags;
        spin_lock_irqsave(&parent->cwd_lock, &cwd_flags);
        strcpy(child->cwd, parent->cwd);
        spin_unlock_irqrestore(&parent->cwd_lock, cwd_flags);
    }

    /* fork keeps the name; a following exec replaces it. */
    memcpy(child->comm, parent->comm, sizeof(child->comm));

    /*
     * The LDT is part of the process, so fork copies it: the TLS blocks are
     * copied with the address space and their base addresses stay valid.
     */
    arch_process_clone_tls(child, parent);

    /*
     * Snapshot address space, VMAs and brk/mmap metadata under mm_lock so a
     * concurrent sibling thread cannot mutate page tables or VMA nodes
     * mid-fork.  SHM and DEVICE VMAs are skipped in both paging_clone_dir()
     * and vma_clone().
     */
    spin_lock(&parent->mm_lock);
    child->brk_start = parent->brk_start;
    child->brk_current = parent->brk_current;
    child->brk_limit = parent->brk_limit;
    child->mmap_hint = parent->mmap_hint;
    child->mmap_top = parent->mmap_top;

    child->page_dir = paging_clone_dir(parent->page_dir, parent->vmas);
    if (child->page_dir == 0)
    {
        spin_unlock(&parent->mm_lock);
        goto fail;
    }

    if (vma_clone(parent->vmas, &child->vmas) < 0)
    {
        spin_unlock(&parent->mm_lock);
        goto fail_dir;
    }
    spin_unlock(&parent->mm_lock);

    /*
     * Descriptor inheritance: snapshot fd_map, flags and handle table
     * atomically under parent->fd_lock.
     */
    {
        uint32_t fd_flags;
        spin_lock_irqsave(&parent->fd_lock, &fd_flags);
        memcpy(child->fd_map, parent->fd_map, sizeof(child->fd_map));
        child->fd_cloexec = parent->fd_cloexec;
        child->fd_nonblock = parent->fd_nonblock;

        if (parent->objects)
        {
            object_handle_table_t *table =
                (object_handle_table_t *)kmalloc(sizeof(*table));

            if (!table)
            {
                spin_unlock_irqrestore(&parent->fd_lock, fd_flags);
                goto fail_vma;
            }
            object_handle_table_init(table);

            if (object_handle_table_duplicate(parent->objects, table) != OBJ_OK)
            {
                spin_unlock_irqrestore(&parent->fd_lock, fd_flags);
                object_handle_table_destroy(table);
                kfree(table);
                goto fail_vma;
            }
            child->objects = table;
        }
        spin_unlock_irqrestore(&parent->fd_lock, fd_flags);
    }

    return child;

fail_vma:
    vma_destroy_all(child->vmas);
    child->vmas = NULL;
fail_dir:
    paging_destroy_dir(child->page_dir);
    child->page_dir = 0;
fail:
    cred_put(child->cred);
    child->cred = NULL;
    kfree(child);
    return NULL;
}

void process_attach_thread(process_t *proc)
{
    if (!proc)
        return;

    __atomic_add_fetch(&proc->thread_count, 1, __ATOMIC_ACQ_REL);
    __atomic_add_fetch(&proc->refcount, 1, __ATOMIC_ACQ_REL);
}

int process_detach_thread(process_t *proc)
{
    uint32_t left;

    if (!proc)
        return 1;

    left = __atomic_sub_fetch(&proc->thread_count, 1, __ATOMIC_ACQ_REL);
    if (left == 0)
    {
        proc->has_exited = 1;

        /* Pending signals die with the process (S7). */
        signal_pending_reset(&proc->sig_pending);
    }

    process_dereference(proc);
    return left == 0;
}

void process_reference(process_t *proc)
{
    if (proc)
        __atomic_add_fetch(&proc->refcount, 1, __ATOMIC_ACQ_REL);
}

void process_dereference(process_t *proc)
{
    if (!proc)
        return;

    if (__atomic_sub_fetch(&proc->refcount, 1, __ATOMIC_ACQ_REL) == 0)
        process_free(proc);
}

/*
 * The address space is torn down here, exactly once: the last reference
 * is the parent's reap of the leader zombie, so no thread can still be
 * using it (the reaper checks on_cpu == 0 first).
 *
 * Order matters: shared-memory mappings must be released BEFORE the
 * directory, because their PTEs point at frames owned by the shm object
 * and paging_destroy_dir() would pmm_free those frames.
 */
void process_free(process_t *proc)
{
    if (!proc)
        return;

    process_release_mappings(proc, proc->page_dir);
    paging_destroy_dir(proc->page_dir);

    if (proc->objects)
    {
        object_handle_table_destroy(proc->objects);
        kfree(proc->objects);
    }

    cred_put(proc->cred);
    proc->cred = NULL;

    if (proc->root)
    {
        vfs_root_put(proc->root);
        proc->root = NULL;
    }

    kfree(proc);
}

process_t *current_proc(void)
{
    sched_task_t *task = sched_get_current();

    return task ? task->proc : NULL;
}

void process_exec_signals(process_t *proc)
{
    if (!proc)
        return;

    /*
     * Caught signals become SIG_DFL, ignored ones stay ignored.  The
     * pending sets and the calling thread's mask survive exec (S7);
     * the other threads were retired by sched_de_thread() already.
     */
    signal_actions_exec(proc->sig_actions);
}

cred_t *process_exec_cred_prepare(uid_t file_uid, gid_t file_gid,
                                  uint16_t file_mode, uint32_t mnt_flags)
{
    cred_t *old = cred_current_get();
    cred_t *next;

    if (!old)
        return NULL;

    /*
     * Auth-A K3/K4: P' = P ∩ I (so an ordinary exec drops every capability),
     * then the set-uid/set-gid bits unless the mount is MS_NOSUID.  The
     * caller passes the executable's VFS security metadata (owner, mode)
     * and its mount flags.
     */
    next = cred_exec_prepare(old, file_uid, file_gid, file_mode, mnt_flags);
    cred_put(old);
    return next;
}

void process_exec_cred_commit(process_t *proc, cred_t *next)
{
    if (!proc || !next)
    {
        cred_put(next);
        return;
    }
    cred_commit(proc, next);
}
