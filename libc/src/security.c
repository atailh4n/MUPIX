// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <security.h>

#include <errno-num.h>
#include <mount.h>
#include <string.h>

/*
 * ACL storage and the single access check (libc/include/security.h).
 *
 * This one source is compiled by the kernel (MUPIX_KERNEL) and by the libc
 * / libsec userspace build.  Only allocation and the kstat counter differ;
 * every permission rule below is identical on both sides of the syscall
 * boundary.
 */

#ifdef MUPIX_KERNEL
#include <kernel/kmalloc.h>
#include <kernel/kstat.h>
#define SEC_ALLOC(size) kmalloc(size)
#define SEC_FREE(ptr) kfree(ptr)
#else
#include <stdlib.h>
#define SEC_ALLOC(size) malloc(size)
#define SEC_FREE(ptr) free(ptr)
#endif

#define ACL_REFCOUNT_FREED 0xDDDDDDDDu

/* ------------------------------------------------------------------ */
/* ACL references                                                     */
/* ------------------------------------------------------------------ */

acl_t *acl_alloc(void)
{
    acl_t *acl = (acl_t *)SEC_ALLOC(sizeof(*acl));

    if (!acl)
        return NULL;

    memset(acl, 0, sizeof(*acl));
    acl->refcnt = 1;
#ifdef MUPIX_KERNEL
    kstat_add(KSTAT_ACL_LIVE, 1);
#endif
    return acl;
}

acl_t *acl_get(acl_t *acl)
{
    if (!acl)
        return NULL;
    __atomic_add_fetch(&acl->refcnt, 1, __ATOMIC_RELAXED);
    return acl;
}

void acl_put(acl_t *acl)
{
    if (!acl)
        return;

    if (__atomic_sub_fetch(&acl->refcnt, 1, __ATOMIC_RELEASE) == 0)
    {
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
#ifdef MUPIX_KERNEL
        kstat_add(KSTAT_ACL_LIVE, -1);
#endif
        memset(acl, 0xDD, sizeof(*acl));
        __atomic_store_n(&acl->refcnt, ACL_REFCOUNT_FREED, __ATOMIC_RELAXED);
        SEC_FREE(acl);
    }
}

acl_t *acl_clone(const acl_t *acl)
{
    acl_t *copy;

    if (!acl)
        return NULL;

    copy = acl_alloc();
    if (!copy)
        return NULL;

    /* refcnt already 1; copy only the entries. */
    copy->n = acl->n;
    for (uint8_t i = 0; i < acl->n; i++)
        copy->e[i] = acl->e[i];
    return copy;
}

/* ------------------------------------------------------------------ */
/* ACL validation and editing                                         */
/* ------------------------------------------------------------------ */

static int acl_tag_rank(uint8_t tag)
{
    switch (tag)
    {
    case ACL_USER_OBJ:  return 0;
    case ACL_USER:      return 1;
    case ACL_GROUP_OBJ: return 2;
    case ACL_GROUP:     return 3;
    case ACL_MASK:      return 4;
    case ACL_OTHER:     return 5;
    default:            return -1;
    }
}

static int acl_tag_known(uint8_t tag)
{
    return acl_tag_rank(tag) >= 0;
}

static int acl_tag_has_qual(uint8_t tag)
{
    return tag == ACL_USER || tag == ACL_GROUP;
}

static const acl_entry_t *acl_find(const acl_t *acl, uint8_t tag, uint32_t qual)
{
    if (!acl)
        return NULL;
    for (uint8_t i = 0; i < acl->n; i++)
        if (acl->e[i].tag == tag && acl->e[i].qual == qual)
            return &acl->e[i];
    return NULL;
}

int acl_validate(const acl_t *acl)
{
    unsigned user_obj = 0, group_obj = 0, other = 0, mask = 0;
    unsigned named = 0;

    if (!acl || acl->n > ACL_MAX_ENTRIES)
        return -EINVAL;

    for (uint8_t i = 0; i < acl->n; i++)
    {
        const acl_entry_t *e = &acl->e[i];

        if (!acl_tag_known(e->tag))
            return -EINVAL;
        if (e->perm & ~ACL_PERM_MASK)
            return -EINVAL;
        if (!acl_tag_has_qual(e->tag) && e->qual != 0)
            return -EINVAL;

        /* Duplicate (tag, qual). */
        for (uint8_t j = 0; j < i; j++)
            if (acl->e[j].tag == e->tag && acl->e[j].qual == e->qual)
                return -EINVAL;

        /* Canonical order: USER_OBJ, USER*, GROUP_OBJ, GROUP*, MASK, OTHER. */
        if (i > 0 && acl_tag_rank(acl->e[i - 1].tag) > acl_tag_rank(e->tag))
            return -EINVAL;

        switch (e->tag)
        {
        case ACL_USER_OBJ:  user_obj++; break;
        case ACL_GROUP_OBJ: group_obj++; break;
        case ACL_OTHER:     other++; break;
        case ACL_MASK:      mask++; break;
        default:            named++; break;
        }
    }

    if (user_obj != 1 || group_obj != 1 || other != 1 || mask > 1)
        return -EINVAL;
    /* A MASK is required when named entries exist (POSIX.1e). */
    if (named > 0 && mask != 1)
        return -EINVAL;

    return 0;
}

int acl_set_entry(acl_t *acl, uint8_t tag, uint32_t qual, uint8_t perm)
{
    int rank;

    if (!acl || !acl_tag_known(tag) || (perm & ~ACL_PERM_MASK))
        return -EINVAL;
    if (!acl_tag_has_qual(tag) && qual != 0)
        return -EINVAL;

    rank = acl_tag_rank(tag);

    for (uint8_t i = 0; i < acl->n; i++)
    {
        if (acl->e[i].tag == tag && acl->e[i].qual == qual)
        {
            acl->e[i].perm = perm;
            return 0;
        }
    }

    if (acl->n >= ACL_MAX_ENTRIES)
        return -ENOSPC;

    /* Insert in canonical order (stable for equal tags: by qualifier). */
    uint8_t at = acl->n;
    for (uint8_t i = 0; i < acl->n; i++)
    {
        const int other_rank = acl_tag_rank(acl->e[i].tag);

        if (other_rank > rank ||
            (other_rank == rank && acl_tag_has_qual(tag) &&
             acl->e[i].qual > qual))
        {
            at = i;
            break;
        }
    }

    for (uint8_t i = acl->n; i > at; i--)
        acl->e[i] = acl->e[i - 1];
    acl->e[at].tag = tag;
    acl->e[at].qual = qual;
    acl->e[at].perm = perm;
    acl->n++;
    return 0;
}

int acl_delete_entry(acl_t *acl, uint8_t tag, uint32_t qual)
{
    if (!acl)
        return -EINVAL;

    for (uint8_t i = 0; i < acl->n; i++)
    {
        if (acl->e[i].tag != tag || acl->e[i].qual != qual)
            continue;
        for (uint8_t j = i; j + 1 < acl->n; j++)
            acl->e[j] = acl->e[j + 1];
        acl->n--;
        return 0;
    }
    return -ENOENT;
}

int acl_from_mode(uint16_t mode, acl_t **out)
{
    acl_t *acl;

    if (!out)
        return -EINVAL;

    acl = acl_alloc();
    if (!acl)
        return -ENOMEM;

    acl_set_entry(acl, ACL_USER_OBJ, 0, (uint8_t)((mode >> 6) & 7u));
    acl_set_entry(acl, ACL_GROUP_OBJ, 0, (uint8_t)((mode >> 3) & 7u));
    acl_set_entry(acl, ACL_OTHER, 0, (uint8_t)(mode & 7u));

    *out = acl;
    return 0;
}

uint16_t acl_to_mode(const acl_t *acl)
{
    const acl_entry_t *user_obj;
    const acl_entry_t *group;
    const acl_entry_t *mask;
    const acl_entry_t *other;

    if (!acl)
        return 0;

    user_obj = acl_find(acl, ACL_USER_OBJ, 0);
    group = acl_find(acl, ACL_GROUP_OBJ, 0);
    mask = acl_find(acl, ACL_MASK, 0);
    other = acl_find(acl, ACL_OTHER, 0);

    return (uint16_t)(((user_obj ? user_obj->perm : 0u) << 6) |
                     ((mask ? mask->perm : (group ? group->perm : 0u)) << 3) |
                     (other ? other->perm : 0u));
}

uint16_t acl_mode_sync(const acl_t *acl, uint16_t old_mode)
{
    return (uint16_t)((acl_to_mode(acl) & MUPIX_MODE_PERM) |
                      (old_mode & ~MUPIX_MODE_PERM));
}

int acl_export(const acl_t *acl, acl_info_t *out)
{
    int rc;

    if (!out)
        return -EINVAL;

    memset(out, 0, sizeof(*out));
    if (!acl)
        return 0;

    rc = acl_validate(acl);
    if (rc < 0)
        return rc;

    out->n = acl->n;
    for (uint8_t i = 0; i < acl->n; i++)
        out->e[i] = acl->e[i];
    return 0;
}

acl_t *acl_import(const acl_info_t *in)
{
    acl_t *acl;

    if (!in || in->n > ACL_MAX_ENTRIES)
        return NULL;

    acl = acl_alloc();
    if (!acl)
        return NULL;

    for (uint32_t i = 0; i < in->n; i++)
    {
        acl->e[i] = in->e[i];
        acl->n++;
    }

    if (acl_validate(acl) < 0)
    {
        acl_put(acl);
        return NULL;
    }
    return acl;
}

/* ------------------------------------------------------------------ */
/* Object security                                                    */
/* ------------------------------------------------------------------ */

void object_security_init(object_security_t *o, uid_t uid, gid_t gid,
                          uint16_t mode)
{
    if (!o)
        return;

    o->owner_uid = uid;
    o->owner_gid = gid;
    o->mode = (uint16_t)(mode & 07777u);
    o->acl = NULL;
}

void object_security_release(object_security_t *o)
{
    if (!o)
        return;

    acl_put(o->acl);
    memset(o, 0, sizeof(*o));
}

void object_security_set_acl(object_security_t *o, acl_t *acl)
{
    acl_t *old;

    if (!o)
        return;

    old = o->acl;
    o->acl = acl_get(acl);
    acl_put(old);
}

void object_security_copy(object_security_t *dst,
                          const object_security_t *src)
{
    if (!dst)
        return;

    if (!src)
    {
        memset(dst, 0, sizeof(*dst));
        return;
    }

    *dst = *src;
    acl_get(dst->acl);
}

acl_t *object_security_set_mode(object_security_t *o, uint16_t mode)
{
    acl_t *old = NULL;
    const uint16_t special = (uint16_t)(mode & 07000u);

    if (!o)
        return NULL;

    o->mode = (uint16_t)((mode & 0777u) | special);

    if (!o->acl)
        return NULL;

    acl_t *acl = acl_clone(o->acl);
    if (!acl)
        return NULL;

    int has_mask = 0;
    for (uint8_t i = 0; i < acl->n; i++)
        if (acl->e[i].tag == ACL_MASK)
            has_mask = 1;

    acl_set_entry(acl, ACL_USER_OBJ, 0, (uint8_t)((mode >> 6) & 7u));
    acl_set_entry(acl, ACL_OTHER, 0, (uint8_t)(mode & 7u));
    if (has_mask)
        acl_set_entry(acl, ACL_MASK, 0, (uint8_t)((mode >> 3) & 7u));
    else
        acl_set_entry(acl, ACL_GROUP_OBJ, 0, (uint8_t)((mode >> 3) & 7u));

    /* The ACL owns the permission bits; the special bits stay from @mode. */
    o->mode = (uint16_t)(acl_to_mode(acl) | special);

    old = o->acl;
    o->acl = acl;
    return old;
}

/* ------------------------------------------------------------------ */
/* Access check                                                       */
/* ------------------------------------------------------------------ */

/* The ACL permission of one entry, with MASK applied when @apply_mask. */
static unsigned acl_effective_perm(const acl_t *acl, const acl_entry_t *e,
                                  int apply_mask)
{
    unsigned perm = e->perm;

    if (apply_mask)
    {
        const acl_entry_t *mask = acl_find(acl, ACL_MASK, 0);

        if (mask)
            perm &= mask->perm;
    }
    return perm;
}

/* Requested R_* bits as ACL rwx bits. */
static unsigned want_to_acl_bits(unsigned want)
{
    unsigned need = 0;

    if (want & R_READ)
        need |= ACL_READ;
    if (want & R_WRITE)
        need |= ACL_WRITE;
    if (want & R_EXEC)
        need |= ACL_EXEC;
    return need;
}

/*
 * Step 4 of the plan: the classic DAC decision.
 *
 * @use_real_ids selects the identity the class is chosen from: euid/egid for
 * security_check(), uid/gid for security_check_access() (access(2)).
 * Supplementary groups are the same in both.
 */
static int dac_granted(const cred_t *c, const object_security_t *o,
                       unsigned want, int use_real_ids)
{
    const uid_t uid = use_real_ids ? c->uid : c->euid;
    const gid_t gid = use_real_ids ? c->gid : c->egid;
    const unsigned need = want_to_acl_bits(want);

    if (need == 0)
        return 1;

    if (!o->acl)
    {
        unsigned bits;

        if (uid == o->owner_uid)
            bits = (o->mode >> 6) & 7u;
        else if (gid == o->owner_gid || cred_in_group(c, o->owner_gid))
            bits = (o->mode >> 3) & 7u;
        else
            bits = o->mode & 7u;

        return (bits & need) == need;
    }

    {
        const acl_t *acl = o->acl;
        const acl_entry_t *e;

        /* 1. Owner: only USER_OBJ, no named entries. */
        if (uid == o->owner_uid)
        {
            e = acl_find(acl, ACL_USER_OBJ, 0);
            return e && (e->perm & need) == need;
        }

        /* 2. Named user for this uid: only that entry, masked. */
        e = acl_find(acl, ACL_USER, uid);
        if (e)
            return (acl_effective_perm(acl, e, 1) & need) == need;

        /* 3. Group class: GROUP_OBJ and named groups that match. */
        {
            int matched = 0;

            if (gid == o->owner_gid || cred_in_group(c, o->owner_gid))
            {
                matched = 1;
                e = acl_find(acl, ACL_GROUP_OBJ, 0);
                if (e && (acl_effective_perm(acl, e, 1) & need) == need)
                    return 1;
            }

            for (uint8_t i = 0; i < acl->n; i++)
            {
                e = &acl->e[i];
                if (e->tag != ACL_GROUP)
                    continue;
                if (e->qual != gid && !cred_in_group(c, e->qual))
                    continue;
                matched = 1;
                if ((acl_effective_perm(acl, e, 1) & need) == need)
                    return 1;
            }

            /*
             * A matched class never falls back to OTHER, and bits are never
             * combined across entries: if no single entry carried them all,
             * the class denies.
             */
            if (matched)
                return 0;
        }

        /* 4. No class matched: OTHER only. */
        e = acl_find(acl, ACL_OTHER, 0);
        return e && (e->perm & need) == need;
    }
}

static int security_check_common(const cred_t *c, const object_security_t *o,
                                 unsigned want, unsigned mnt_flags, int is_dir,
                                 int use_real_ids)
{
    unsigned dac;

    if (!c || !o)
        return -EINVAL;
    if ((want & ~(R_READ | R_WRITE | R_EXEC | R_SETATTR)) != 0)
        return -EINVAL;

    /* 1. Read-only mount refuses writes and attribute changes. */
    if ((want & (R_WRITE | R_SETATTR)) && (mnt_flags & MS_RDONLY))
        return -EROFS;

    /* 2. No-exec applies to executing a file, never to searching a dir. */
    if ((want & R_EXEC) && !is_dir && (mnt_flags & MS_NOEXEC))
        return -EACCES;

    /* 3. Attribute changes need ownership or CAP_FOWNER. */
    if ((want & R_SETATTR) && c->euid != o->owner_uid &&
        !cred_has_cap(c, CAP_FOWNER))
        return -EPERM;

    /* 4. DAC / ACL. */
    dac = want & (R_READ | R_WRITE | R_EXEC);
    if (dac == 0 || dac_granted(c, o, dac, use_real_ids))
        return 0;

    /* 5. Capability override, only after DAC denied. */
    {
        unsigned remaining = dac;

        if (cred_has_cap(c, CAP_DAC_OVERRIDE))
        {
            remaining &= ~(R_READ | R_WRITE);
            if ((remaining & R_EXEC) && (is_dir || (o->mode & 0111u)))
                remaining &= ~R_EXEC;
        }
        if (remaining && cred_has_cap(c, CAP_DAC_READ_SEARCH))
        {
            remaining &= ~R_READ;
            if ((remaining & R_EXEC) && is_dir)
                remaining &= ~R_EXEC;
        }

        /* 6. Still denied. */
        return remaining ? -EACCES : 0;
    }
}

int security_check(const cred_t *c, const object_security_t *o, unsigned want,
                   unsigned mnt_flags, int is_dir)
{
    return security_check_common(c, o, want, mnt_flags, is_dir, 0);
}

int security_check_access(const cred_t *c, const object_security_t *o,
                          unsigned want, unsigned mnt_flags, int is_dir)
{
    return security_check_common(c, o, want, mnt_flags, is_dir, 1);
}

int security_check_chown(const cred_t *c, const object_security_t *o,
                         uid_t new_uid, gid_t new_gid, unsigned mnt_flags)
{
    if (!c || !o)
        return -EINVAL;

    if (mnt_flags & MS_RDONLY)
        return -EROFS;

    if (new_uid != o->owner_uid && !cred_has_cap(c, CAP_CHOWN))
        return -EPERM;

    if (new_gid != o->owner_gid)
    {
        const int owner = (c->euid == o->owner_uid);
        const int allowed_group =
            owner && (new_gid == c->egid || cred_in_group(c, new_gid));

        if (!allowed_group && !cred_has_cap(c, CAP_CHOWN))
            return -EPERM;
    }

    return 0;
}

int security_check_setuid_family(const cred_t *c, int which, uid_t v,
                                 cred_t *out)
{
    if (!c)
        return -EINVAL;

    switch (which)
    {
    case SEC_SETUID:
        if (cred_has_cap(c, CAP_SETUID))
        {
            if (out)
            {
                out->uid = v;
                out->euid = v;
                out->suid = v;
            }
            return 0;
        }
        if (v == c->uid || v == c->suid)
        {
            if (out)
                out->euid = v;
            return 0;
        }
        return -EPERM;

    case SEC_SETEUID:
        if (cred_has_cap(c, CAP_SETUID) || v == c->uid || v == c->suid ||
            v == c->euid)
        {
            if (out)
                out->euid = v;
            return 0;
        }
        return -EPERM;

    case SEC_SETGID:
        if (cred_has_cap(c, CAP_SETGID))
        {
            if (out)
            {
                out->gid = v;
                out->egid = v;
                out->sgid = v;
            }
            return 0;
        }
        if (v == c->gid || v == c->sgid)
        {
            if (out)
                out->egid = v;
            return 0;
        }
        return -EPERM;

    case SEC_SETEGID:
        if (cred_has_cap(c, CAP_SETGID) || v == c->gid || v == c->sgid ||
            v == c->egid)
        {
            if (out)
                out->egid = v;
            return 0;
        }
        return -EPERM;

    default:
        return -EINVAL;
    }
}
