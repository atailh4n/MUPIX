// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/process.h>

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

static void process_init_common(process_t *p, uint32_t pid)
{
    memset(p, 0, sizeof(*p));
    p->pid = pid;
    p->leader_tid = pid;
    p->refcount = 2;     /* the creating thread + the process identity */
    p->thread_count = 1;
    p->page_dir = 0;    /* kernel address space */
    strcpy(p->cwd, "/");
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
    return p;
}

process_t *process_fork(process_t *parent, uint32_t pid)
{
    process_t *child = (process_t *)kmalloc(sizeof(*child));

    if (!child)
        return NULL;

    process_init_common(child, pid);

    if (!parent)
        return child;

    child->parent_pid = parent->pid;
    child->uid = parent->uid;
    child->gid = parent->gid;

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
        proc->has_exited = 1;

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

    kfree(proc);
}

process_t *current_proc(void)
{
    sched_task_t *task = sched_get_current();

    return task ? task->proc : NULL;
}
