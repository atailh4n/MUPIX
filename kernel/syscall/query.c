// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <cred.h>
#include <mount.h>
#include <query.h>

#include <arch/paging.h>

#include <kernel/errno.h>
#include <kernel/ipc.h>
#include <kernel/kmalloc.h>
#include <kernel/object.h>
#include <kernel/pmm.h>
#include <kernel/process.h>
#include <kernel/query.h>
#include <kernel/sched.h>
#include <kernel/time.h>
#include <kernel/vfs.h>
#include <kernel/vma.h>

#include "internal.h"

/*
 * Information-class syscall (task 02 §3.4): one call, one class, no
 * persistent state and no VFS path.  Authority follows Auth-A: the
 * caller's credential is snapshotted once at entry, a process class is
 * free for the caller's own process, otherwise it needs the target's
 * euid to match or CAP_DAC_READ_SEARCH (effective).  ENDPOINT_LIST has
 * its own CAP_DAC_READ_SEARCH gate; system classes only accept target 0.
 *
 * Every class snapshots under the owning lock into a kernel bounce
 * buffer and copies to the user pointer afterwards: no usercopy ever
 * runs under a lock.
 */

/* ------------------------------------------------------------------ */
/* Small wire helpers                                                  */
/* ------------------------------------------------------------------ */

static int query_read_hdr(void *ubuf, query_list_hdr_t *hdr)
{
    if (copy_from_user(hdr, ubuf, sizeof(*hdr)) < 0)
        return -EFAULT;
    return 0;
}

static intptr_t query_list_finish(void *ubuf, query_list_hdr_t *hdr,
                                  const void *records, uint32_t written,
                                  size_t rec_size)
{
    hdr->count = written;
    hdr->reserved = 0;
    if (copy_to_user(ubuf, hdr, sizeof(*hdr)) < 0)
        return -EFAULT;
    if (written > 0 &&
        copy_to_user((uint8_t *)ubuf + sizeof(*hdr), records,
                     (size_t)written * rec_size) < 0)
        return -EFAULT;
    return (intptr_t)(sizeof(*hdr) + (size_t)written * rec_size);
}

static intptr_t query_single_copy(void *ubuf, size_t len, const void *rec,
                                  size_t rec_size)
{
    if (len < rec_size)
        return -ERANGE;
    if (copy_to_user(ubuf, rec, rec_size) < 0)
        return -EFAULT;
    return (intptr_t)rec_size;
}

/* Capacity of a list buffer in whole records (len already validated). */
static uint32_t query_capacity(size_t len, size_t rec_size)
{
    return (uint32_t)((len - sizeof(query_list_hdr_t)) / rec_size);
}

/* ------------------------------------------------------------------ */
/* Process classes: shared scan                                        */
/* ------------------------------------------------------------------ */

typedef struct query_scan
{
    const cred_t *caller;
    uint32_t caller_pid;
    unsigned int cls;
    int32_t only_pid;   /* > 0: restrict to this process */
    void *records;
    uint32_t capacity;
    uint32_t index;
    uint32_t total;
    uint32_t written;
} query_scan_t;

/*
 * Runs under sched_state_lock (sched_visit_tasks).  Visibility is decided
 * BEFORE a row is counted, so an unauthorized process never influences
 * total, index or the returned rows.  cred_proc_get() under the scheduler
 * lock follows the existing sched_state_lock -> cred_lock order.
 */
static int query_scan_visit(void *ctxp, process_t *p, sched_task_t *t)
{
    query_scan_t *s = (query_scan_t *)ctxp;
    cred_t *target_cred;
    int visible;

    if (!p || !t || p->pid == 0) /* CPU-local idle contexts are not processes */
        return 0;
    if (s->only_pid > 0 && p->pid != (uint32_t)s->only_pid)
        return 0;
    if (s->cls == QUERY_PROC_BASIC && t->pid != p->pid)
        return 0; /* one row per process: the leader represents it */

    target_cred = cred_proc_get(p);
    visible = query_cred_can_read(s->caller, target_cred,
                                  p->pid == s->caller_pid);
    cred_put(target_cred);
    if (!visible)
        return 0;

    if (s->total >= s->index && s->written < s->capacity)
    {
        if (s->cls == QUERY_PROC_BASIC)
        {
            query_proc_basic_t *r =
                (query_proc_basic_t *)((uint8_t *)s->records +
                                       (size_t)s->written *
                                           sizeof(query_proc_basic_t));

            memset(r, 0, sizeof(*r));
            r->pid = (int32_t)p->pid;
            r->ppid = (int32_t)p->parent_pid;
            r->pgid = p->pgid;
            r->sid = 0; /* sessions arrive with task 04 */
            r->state = (p->has_exited || p->group_exit)
                           ? QUERY_STATE_ZOMBIE
                           : (uint32_t)t->state;
            r->start_seq = p->start_seq;
            query_name_copy(r->comm, sizeof(r->comm), p->comm);
        }
        else
        {
            query_thread_basic_t *r =
                (query_thread_basic_t *)((uint8_t *)s->records +
                                         (size_t)s->written *
                                             sizeof(query_thread_basic_t));

            memset(r, 0, sizeof(*r));
            r->tid = (int32_t)t->pid;
            r->pid = (int32_t)p->pid;
            r->state = (uint32_t)t->state;
            r->priority = t->priority;
            r->cpu = t->on_cpu ? (int32_t)(t->on_cpu - 1u) : -1;
            query_name_copy(r->comm, sizeof(r->comm), p->comm);
        }
        s->written++;
    }
    s->total++;
    return 0;
}

/*
 * PROC_BASIC / THREAD_BASIC.  Both are always lists: a specific pid yields
 * a header plus one (PROC_BASIC) or all of its threads (THREAD_BASIC).
 * @only_pid is 0 for SYS_QUERY_ALL, else the resolved process identity.
 */
static intptr_t query_proc_or_thread_list(unsigned int cls, int32_t only_pid,
                                          void *ubuf, size_t len,
                                          const cred_t *caller,
                                          uint32_t caller_pid)
{
    const size_t rec_size = (cls == QUERY_PROC_BASIC)
                                ? sizeof(query_proc_basic_t)
                                : sizeof(query_thread_basic_t);
    query_list_hdr_t hdr;
    query_scan_t scan;
    void *records;
    intptr_t rc;

    if (len < sizeof(hdr) + rec_size)
        return -ERANGE;
    if (query_read_hdr(ubuf, &hdr) < 0)
        return -EFAULT;

    records = kmalloc((size_t)query_capacity(len, rec_size) * rec_size);
    if (!records)
        return -ENOMEM;

    memset(&scan, 0, sizeof(scan));
    scan.caller = caller;
    scan.caller_pid = caller_pid;
    scan.cls = cls;
    scan.only_pid = only_pid;
    scan.records = records;
    scan.capacity = query_capacity(len, rec_size);
    scan.index = hdr.index;

    sched_visit_tasks(query_scan_visit, &scan);

    hdr.total = scan.total;
    rc = query_list_finish(ubuf, &hdr, records, scan.written, rec_size);
    kfree(records);
    return rc;
}

/* ------------------------------------------------------------------ */
/* PROC_CRED                                                          */
/* ------------------------------------------------------------------ */

static intptr_t query_proc_cred(process_t *proc, void *ubuf, size_t len)
{
    query_proc_cred_t rec;
    cred_t *cred;

    if (len < sizeof(rec))
        return -ERANGE;

    cred = cred_proc_get(proc);
    if (!cred)
        return -ESRCH;

    memset(&rec, 0, sizeof(rec));
    rec.uid = cred->uid;
    rec.euid = cred->euid;
    rec.suid = cred->suid;
    rec.gid = cred->gid;
    rec.egid = cred->egid;
    rec.sgid = cred->sgid;
    rec.ngroups = cred->ngroups;
    for (uint32_t i = 0; i < (uint32_t)cred->ngroups && i < NGROUPS_MAX; i++)
        rec.groups[i] = cred->groups[i];
    rec.cap_permitted = (uint64_t)cred->cap_permitted;
    rec.cap_effective = (uint64_t)cred->cap_effective;
    rec.cap_inheritable = (uint64_t)cred->cap_inheritable;
    cred_put(cred);

    return query_single_copy(ubuf, len, &rec, sizeof(rec));
}

/* ------------------------------------------------------------------ */
/* PROC_VM                                                            */
/* ------------------------------------------------------------------ */

static intptr_t query_proc_vm(process_t *proc, void *ubuf, size_t len)
{
    query_proc_vm_t rec;

    if (len < sizeof(rec))
        return -ERANGE;

    memset(&rec, 0, sizeof(rec));
    {
        uint32_t flags;

        spin_lock_irqsave(&proc->mm_lock, &flags);
        for (const vma_t *v = proc->vmas; v; v = v->next)
        {
            rec.vm_bytes += (uint64_t)(v->end - v->start);
            rec.vma_count++;
            if (v->kind == VMA_KIND_STACK && rec.stack_base == 0)
                rec.stack_base = (uint64_t)v->start;
        }
        rec.brk = (uint64_t)proc->brk_current;
        /*
         * Walk the TARGET's page directory, not the active one: the caller
         * is a different address space.  mm_lock keeps its tables stable.
         */
        if (proc->page_dir)
            rec.rss_bytes = paging_user_rss(proc->page_dir);
        spin_unlock_irqrestore(&proc->mm_lock, flags);
    }

    return query_single_copy(ubuf, len, &rec, sizeof(rec));
}

/* ------------------------------------------------------------------ */
/* PROC_HANDLES                                                       */
/* ------------------------------------------------------------------ */

static intptr_t query_proc_handles(process_t *proc, void *ubuf, size_t len)
{
    query_list_hdr_t hdr;
    query_proc_handle_t *records;
    uint32_t capacity;
    uint32_t total = 0;
    uint32_t written = 0;
    uint32_t flags;
    intptr_t rc;

    if (len < sizeof(hdr) + sizeof(query_proc_handle_t))
        return -ERANGE;
    if (query_read_hdr(ubuf, &hdr) < 0)
        return -EFAULT;

    capacity = query_capacity(len, sizeof(query_proc_handle_t));
    records = kmalloc((size_t)capacity * sizeof(*records));
    if (!records)
        return -ENOMEM;

    spin_lock_irqsave(&proc->fd_lock, &flags);

    if (proc->objects)
    {
        object_handle_table_t *tbl = proc->objects;

        for (uint32_t slot = 1; slot < OBJECT_HANDLE_TABLE_CAPACITY; slot++)
        {
            object_header_t *obj = tbl->slots[slot].object;

            if (!obj)
                continue;
            total++;
            if (total - 1 < hdr.index || written >= capacity)
                continue;

            {
                query_proc_handle_t *r = &records[written];
                const handle_t handle =
                    (handle_t)((slot & 0xFFFFu) |
                               ((tbl->slots[slot].generation & 0xFFFFu)
                                << 16));

                memset(r, 0, sizeof(*r));
                r->handle_id = (uint32_t)handle;
                r->granted_access = tbl->slots[slot].granted_access;
                for (int fd = 0; fd < FD_MAX; fd++)
                {
                    if (proc->fd_map[fd] != handle)
                        continue;
                    if (proc->fd_cloexec & (1ull << fd))
                        r->flags |= QUERY_HANDLE_FD_CLOEXEC;
                    if (proc->fd_nonblock & (1ull << fd))
                        r->flags |= QUERY_HANDLE_FD_NONBLOCK;
                    break;
                }
                query_name_copy(r->type, sizeof(r->type),
                                obj->type ? obj->type->name : NULL);
                written++;
            }
        }
    }

    spin_unlock_irqrestore(&proc->fd_lock, flags);

    hdr.total = total;
    rc = query_list_finish(ubuf, &hdr, records, written, sizeof(*records));
    kfree(records);
    return rc;
}

/* ------------------------------------------------------------------ */
/* ENDPOINT_LIST                                                      */
/* ------------------------------------------------------------------ */

static intptr_t query_endpoint_list(void *ubuf, size_t len)
{
    query_list_hdr_t hdr;
    query_endpoint_info_t *records;
    uint32_t capacity;
    uint32_t total = 0;
    uint32_t written = 0;
    intptr_t rc;

    if (len < sizeof(hdr) + sizeof(query_endpoint_info_t))
        return -ERANGE;
    if (query_read_hdr(ubuf, &hdr) < 0)
        return -EFAULT;

    capacity = query_capacity(len, sizeof(query_endpoint_info_t));
    records = kmalloc((size_t)capacity * sizeof(*records));
    if (!records)
        return -ENOMEM;

    if (ipc_endpoint_enumerate(0, NULL, &total) == 0)
    {
        for (uint32_t i = 0; i < capacity && hdr.index + i < total; i++)
        {
            ipc_endpoint_info_t info;

            if (ipc_endpoint_enumerate(hdr.index + i, &info, &total) != 0)
                break;
            memset(&records[written], 0, sizeof(records[written]));
            records[written].endpoint_id = info.endpoint_id;
            records[written].owner_pid = (int32_t)info.owner_pid;
            records[written].mode = info.mode;
            query_name_copy(records[written].type,
                            sizeof(records[written].type), info.type);
            written++;
        }
    }

    hdr.total = total;
    rc = query_list_finish(ubuf, &hdr, records, written,
                           sizeof(*records));
    kfree(records);
    return rc;
}

/* ------------------------------------------------------------------ */
/* MOUNT_LIST                                                         */
/* ------------------------------------------------------------------ */

static intptr_t query_mount_list(void *ubuf, size_t len)
{
    query_list_hdr_t hdr;
    query_mount_info_t *records;
    uint32_t capacity;
    uint32_t total = 0;
    uint32_t written = 0;
    intptr_t rc;

    if (len < sizeof(hdr) + sizeof(query_mount_info_t))
        return -ERANGE;
    if (query_read_hdr(ubuf, &hdr) < 0)
        return -EFAULT;

    capacity = query_capacity(len, sizeof(query_mount_info_t));
    records = kmalloc((size_t)capacity * sizeof(*records));
    if (!records)
        return -ENOMEM;

    if (vfs_mount_enumerate(0, NULL, &total) == VFS_OK)
    {
        for (uint32_t i = 0; i < capacity && hdr.index + i < total; i++)
        {
            vfs_mount_info_t info;

            if (vfs_mount_enumerate(hdr.index + i, &info, &total) != VFS_OK)
                break;
            memset(&records[written], 0, sizeof(records[written]));
            records[written].id = info.id;
            records[written].flags = info.flags;
            memcpy(records[written].fstype, info.fstype,
                   sizeof(records[written].fstype));
            memcpy(records[written].source, info.source,
                   sizeof(records[written].source));
            memcpy(records[written].target, info.target,
                   sizeof(records[written].target));
            records[written].target[sizeof(records[written].target) - 1] = '\0';
            records[written].fstype[sizeof(records[written].fstype) - 1] = '\0';
            records[written].source[sizeof(records[written].source) - 1] = '\0';
            written++;
        }
    }
    else
    {
        /* No namespace mounted: an empty list, not an error. */
        total = 0;
    }

    hdr.total = total;
    rc = query_list_finish(ubuf, &hdr, records, written,
                           sizeof(*records));
    kfree(records);
    return rc;
}

/* ------------------------------------------------------------------ */
/* SYS_MEM / SYS_UPTIME                                               */
/* ------------------------------------------------------------------ */

static intptr_t query_sys_mem(void *ubuf, size_t len)
{
    query_sys_mem_t rec;
    const pmm_stats_t stats = pmm_get_stats();

    memset(&rec, 0, sizeof(rec));
    rec.total_bytes = (uint64_t)stats.total_frames * PMM_FRAME_SIZE;
    rec.free_bytes = (uint64_t)stats.free_frames * PMM_FRAME_SIZE;
    rec.used_bytes = (uint64_t)stats.used_frames * PMM_FRAME_SIZE;
    rec.unmanaged_bytes = (uint64_t)stats.unmanaged_bytes;
    rec.page_size = PMM_FRAME_SIZE;
    return query_single_copy(ubuf, len, &rec, sizeof(rec));
}

static intptr_t query_sys_uptime(void *ubuf, size_t len)
{
    query_sys_uptime_t rec;

    rec.uptime_ns = time_monotonic_ns();
    rec.boot_realtime_ns = time_boot_realtime_ns();
    return query_single_copy(ubuf, len, &rec, sizeof(rec));
}

/* ------------------------------------------------------------------ */
/* Target resolution and authority                                    */
/* ------------------------------------------------------------------ */

static int32_t query_resolve_target(int32_t target, uint32_t caller_pid)
{
    if (target == SYS_QUERY_SELF)
        return (int32_t)caller_pid;
    return target;
}

/* Authority for one process class; @proc is pinned by the caller. */
static int query_check_process_authority(const cred_t *caller,
                                         process_t *proc, uint32_t caller_pid)
{
    cred_t *target;
    int ok;

    target = cred_proc_get(proc);
    if (!target)
        return -ESRCH;
    ok = query_cred_can_read(caller, target, proc->pid == caller_pid);
    cred_put(target);
    return ok ? 0 : -EACCES;
}

/* ------------------------------------------------------------------ */
/* Entry point                                                        */
/* ------------------------------------------------------------------ */

intptr_t sys_query_class(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    int32_t target;
    uint32_t cls;
    void *ubuf = (void *)a2;
    const size_t len = (size_t)a3;
    cred_t *caller;
    uint32_t caller_pid = 0;
    intptr_t rc;

    (void)a4;
    (void)a5;

    if (!ubuf)
        return -EFAULT;
    if (len > QUERY_MAX_LEN)
        return -EINVAL;
    if (arg_to_i32(a0, &target) < 0)
        return -EINVAL;
    if (arg_to_u32(a1, &cls) < 0)
        return -EINVAL;

    caller = cred_current_get();
    {
        process_t *cur = current_proc();

        if (cur)
            caller_pid = cur->pid;
    }

    switch (cls)
    {
    case QUERY_PROC_BASIC:
    case QUERY_THREAD_BASIC:
    {
        int32_t only = 0;
        int is_list_all = target == SYS_QUERY_ALL;

        if (!caller)
        {
            rc = -ESRCH;
            break;
        }
        if (!is_list_all)
        {
            const int32_t pid = query_resolve_target(target, caller_pid);

            if (pid <= 0)
            {
                rc = -EINVAL;
                break;
            }
            {
                process_t *proc = NULL;

                rc = sched_find_process((uint32_t)pid, &proc);
                if (rc < 0)
                    break;
                rc = query_check_process_authority(caller, proc, caller_pid);
                if (rc == 0)
                    only = pid;
                process_dereference(proc);
            }
            if (rc < 0)
                break;
        }
        rc = query_proc_or_thread_list(cls, only, ubuf, len, caller,
                                       caller_pid);
        break;
    }

    case QUERY_PROC_CRED:
    case QUERY_PROC_VM:
    case QUERY_PROC_HANDLES:
    {
        const int32_t pid = query_resolve_target(target, caller_pid);
        process_t *proc = NULL;

        if (!caller)
        {
            rc = -ESRCH;
            break;
        }
        if (target == SYS_QUERY_ALL || pid <= 0)
        {
            rc = -EINVAL;
            break;
        }
        rc = sched_find_process((uint32_t)pid, &proc);
        if (rc < 0)
            break;
        rc = query_check_process_authority(caller, proc, caller_pid);
        if (rc == 0)
        {
            if (cls == QUERY_PROC_CRED)
                rc = query_proc_cred(proc, ubuf, len);
            else if (cls == QUERY_PROC_VM)
                rc = query_proc_vm(proc, ubuf, len);
            else
                rc = query_proc_handles(proc, ubuf, len);
        }
        process_dereference(proc);
        break;
    }

    case QUERY_ENDPOINT_LIST:
        if (target != SYS_QUERY_ALL)
            rc = -EINVAL;
        else if (!query_cred_can_list_endpoints(caller))
            rc = -EACCES;
        else
            rc = query_endpoint_list(ubuf, len);
        break;

    case QUERY_MOUNT_LIST:
        rc = (target != SYS_QUERY_ALL) ? -EINVAL : query_mount_list(ubuf, len);
        break;

    case QUERY_SYS_MEM:
        rc = (target != SYS_QUERY_ALL) ? -EINVAL : query_sys_mem(ubuf, len);
        break;

    case QUERY_SYS_UPTIME:
        rc = (target != SYS_QUERY_ALL) ? -EINVAL : query_sys_uptime(ubuf, len);
        break;

    default:
        rc = -EINVAL;
        break;
    }

    cred_put(caller);
    return rc;
}
