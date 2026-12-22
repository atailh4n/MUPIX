// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <cred.h>

#include <errno-num.h>
#include <mount.h>
#include <kernel/kmalloc.h>
#include <kernel/kstat.h>
#include <kernel/panic.h>
#include <kernel/process.h>
#include <arch/spinlock.h>

#include <string.h>

/*
 * Credentials (libc/include/cred.h, Auth-A §3.1).
 *
 * Immutable published objects plus copy-on-write updates:
 *
 *     c = cred_prepare(proc->cred);
 *     c->euid = ...;
 *     cred_commit(proc, c);
 *
 * The refcount uses the documented memory model: relaxed get, release
 * put, acquire fence before the final free.  A freed cred is poisoned
 * with 0xDD so a double put is reported instead of silently freeing a
 * live object's memory twice.
 */

#define CRED_REFCOUNT_FREED 0xDDDDDDDDu
#define CRED_POISON_BYTE 0xDDu

static cred_bug_hook_t cred_bug_hook;

static void cred_bug(const char *reason)
{
    if (cred_bug_hook)
        cred_bug_hook(reason);
    else
        panic(reason);
}

void cred_set_bug_hook(cred_bug_hook_t hook)
{
    cred_bug_hook = hook;
}

static int cred_is_freed(const cred_t *c)
{
    return __atomic_load_n(&c->refcnt, __ATOMIC_RELAXED) ==
           CRED_REFCOUNT_FREED;
}

cred_t *cred_alloc_initial(void)
{
    cred_t *c = (cred_t *)kmalloc(sizeof(*c));

    if (!c)
        return NULL;

    memset(c, 0, sizeof(*c));
    c->refcnt = 1;
    kstat_add(KSTAT_CRED_LIVE, 1);
    return c;
}

cred_t *cred_get(cred_t *c)
{
    if (!c)
        return NULL;
    if (cred_is_freed(c))
    {
        cred_bug("cred_get on a freed cred");
        return NULL;
    }
    __atomic_add_fetch(&c->refcnt, 1, __ATOMIC_RELAXED);
    return c;
}

void cred_put(cred_t *c)
{
    unsigned int refs;

    if (!c)
        return;

    refs = __atomic_load_n(&c->refcnt, __ATOMIC_RELAXED);
    if (refs == CRED_REFCOUNT_FREED)
    {
        cred_bug("cred_put: double put of a freed cred");
        return;
    }
    if (refs == 0)
    {
        cred_bug("cred_put: put without a reference");
        return;
    }

    if (__atomic_sub_fetch(&c->refcnt, 1, __ATOMIC_RELEASE) == 0)
    {
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        kstat_add(KSTAT_CRED_LIVE, -1);
        memset(c, CRED_POISON_BYTE, sizeof(*c));
        __atomic_store_n(&c->refcnt, CRED_REFCOUNT_FREED, __ATOMIC_RELAXED);
        kfree(c);
    }
}

cred_t *cred_prepare(const cred_t *c)
{
    cred_t *copy;

    if (!c)
        return NULL;

    copy = cred_alloc_initial();
    if (!copy)
        return NULL;

    memcpy(copy, c, sizeof(*copy));
    copy->refcnt = 1;
    return copy;
}

void cred_commit(struct process *proc, cred_t *new_cred)
{
    cred_t *old;
    uint32_t flags;

    if (!proc || !new_cred)
        return;

    spin_lock_irqsave(&proc->cred_lock, &flags);
    old = proc->cred;
    proc->cred = new_cred;
    spin_unlock_irqrestore(&proc->cred_lock, flags);

    if (old == new_cred)
    {
        /* Caller passed an extra reference to the installed cred. */
        cred_put(new_cred);
        return;
    }
    cred_put(old);
}

cred_t *cred_current_get(void)
{
    process_t *proc = current_proc();

    return cred_proc_get(proc);
}

cred_t *cred_proc_get(process_t *proc)
{
    cred_t *cred;
    uint32_t flags;

    if (!proc)
        return NULL;

    spin_lock_irqsave(&proc->cred_lock, &flags);
    cred = cred_get(proc->cred);
    spin_unlock_irqrestore(&proc->cred_lock, flags);
    return cred;
}

int cred_dominated_by(const cred_t *a, const cred_t *b)
{
    if (!a || !b)
        return 0;

    if (a->uid != b->uid || a->euid != b->euid || a->suid != b->suid)
        return 0;
    if (a->gid != b->gid || a->egid != b->egid || a->sgid != b->sgid)
        return 0;
    if ((a->cap_permitted & ~b->cap_permitted) != 0)
        return 0;
    if ((a->cap_effective & ~b->cap_effective) != 0)
        return 0;
    if ((a->cap_inheritable & ~b->cap_inheritable) != 0)
        return 0;

    for (uint8_t i = 0; i < a->ngroups; i++)
        if (!cred_in_group(b, a->groups[i]))
            return 0;

    return 1;
}

int cred_set_groups(cred_t *c, const gid_t *groups, size_t n)
{
    uint8_t unique = 0;

    if (!c || n > NGROUPS_MAX || (n > 0 && !groups))
        return -EINVAL;

    for (size_t i = 0; i < n; i++)
    {
        gid_t value = groups[i];
        size_t j = i;

        /* Insertion sort; works in place when groups aliases c->groups. */
        while (j > 0 && c->groups[j - 1] > value)
        {
            c->groups[j] = c->groups[j - 1];
            j--;
        }
        c->groups[j] = value;
    }

    for (size_t i = 0; i < n; i++)
        if (unique == 0 || c->groups[unique - 1] != c->groups[i])
            c->groups[unique++] = c->groups[i];

    c->ngroups = unique;
    return 0;
}

void cred_set_caps(cred_t *c, cap_t permitted, cap_t effective,
                   cap_t inheritable)
{
    if (!c)
        return;

    c->cap_permitted = permitted;
    c->cap_effective = effective & permitted;
    c->cap_inheritable = inheritable & permitted;
}

int cred_cap_drop(cred_t *c, cap_t permitted_mask, cap_t effective_mask,
                  cap_t inheritable_mask)
{
    if (!c)
        return -EINVAL;

    c->cap_permitted = cap_clear(c->cap_permitted, permitted_mask);
    c->cap_effective = cap_clear(c->cap_effective, effective_mask);
    c->cap_inheritable = cap_clear(c->cap_inheritable, inheritable_mask);

    /* Dropping from permitted may have invalidated the subsets. */
    c->cap_effective &= c->cap_permitted;
    c->cap_inheritable &= c->cap_permitted;
    return 0;
}

int cred_cap_set_inheritable(cred_t *c, cap_t mask)
{
    if (!c)
        return -EINVAL;

    /*
     * Set the inheritable set to @mask, bounded by permitted: a bit can
     * never be inheritable without being permitted.  This is POSIX
     * capset semantics (raise within permitted is allowed); the set
     * still cannot exceed what the process already holds.
     */
    c->cap_inheritable = mask & c->cap_permitted;
    return 0;
}

cred_t *cred_exec_prepare(const cred_t *old, uid_t file_uid, gid_t file_gid,
                          uint16_t file_mode, uint32_t mnt_flags)
{
    cap_exec_state_t caps;
    cred_t *next;

    if (!old)
        return NULL;

    next = cred_prepare(old);
    if (!next)
        return NULL;

    caps = cap_exec_transition(old->cap_permitted, old->cap_inheritable);
    next->cap_permitted = caps.permitted;
    next->cap_effective = caps.effective;
    next->cap_inheritable = caps.inheritable;

    /*
     * K4: the set-uid/set-gid bits change the effective and saved ids to the
     * file's owner.  A mount with MS_NOSUID ignores them, and capabilities
     * are not touched either way.
     */
    if (!(mnt_flags & MS_NOSUID))
    {
        if (file_mode & MUPIX_MODE_SETUID)
        {
            next->euid = file_uid;
            next->suid = file_uid;
        }
        if (file_mode & MUPIX_MODE_SETGID)
        {
            next->egid = file_gid;
            next->sgid = file_gid;
        }
    }

    return next;
}
