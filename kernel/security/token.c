// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/token.h>

#include <kernel/audit.h>
#include <kernel/errno.h>
#include <kernel/fd.h>
#include <kernel/kstat.h>
#include <kernel/object.h>
#include <kernel/process.h>
#include <kernel/time.h>

#include <arch/spinlock.h>
#include <string.h>

/*
 * Credential tokens (Auth-A §3.7, K8).
 *
 * The token body is immutable after creation except for the ONE_SHOT
 * consumed flag, which is protected by @lock together with the expiry
 * decision.  The cred it carries is a normal referenced cred_t: the token
 * owns one reference from creation to object destruction.
 */
typedef struct token_body {
    cred_t *cred;       /* immutable token credential (one reference) */
    uint32_t flags;     /* TOKEN_ONE_SHOT */
    uint64_t expires_ns; /* absolute monotonic ns, 0 = never */
    spinlock_t lock;    /* protects @consumed */
    uint8_t consumed;
} token_body_t;

static void token_destroy(object_header_t *object)
{
    token_body_t *tok = (token_body_t *)object_body(object);

    if (!tok)
        return;
    cred_put(tok->cred);
    tok->cred = NULL;
    kstat_add(KSTAT_TOKEN_LIVE, -1);
}

static object_type_t token_type_desc = {
    .name = "cred_token",
    .destroy = token_destroy,
};

struct object_type *token_object_type(void)
{
    return &token_type_desc;
}

/* Sort and deduplicate @groups in place; returns the new count or -EINVAL. */
static int token_normalize_groups(gid_t *groups, uint32_t n)
{
    if (n > NGROUPS_MAX)
        return -EINVAL;

    for (uint32_t i = 0; i < n; i++)
    {
        for (uint32_t j = i + 1; j < n; j++)
        {
            if (groups[j] < groups[i])
            {
                const gid_t tmp = groups[i];

                groups[i] = groups[j];
                groups[j] = tmp;
            }
        }
    }

    uint32_t out = 0;
    for (uint32_t i = 0; i < n; i++)
    {
        if (out == 0 || groups[out - 1] != groups[i])
            groups[out++] = groups[i];
    }
    return (int)out;
}

static int groups_equal(const gid_t *a, uint32_t na, const gid_t *b, uint32_t nb)
{
    if (na != nb)
        return 0;
    for (uint32_t i = 0; i < na; i++)
        if (a[i] != b[i])
            return 0;
    return 1;
}

int token_create(const cred_spec_t *spec, unsigned flags, uint64_t expires_ns)
{
    cred_t *issuer;
    cred_t *cred;
    object_security_t security;
    object_header_t *object;
    token_body_t *tok;
    gid_t groups[NGROUPS_MAX];
    int ngroups;
    int fd;

    if (!spec || (flags & ~TOKEN_ONE_SHOT) != 0)
        return -EINVAL;
    if (spec->effective & ~spec->permitted)
        return -EINVAL;
    if (spec->inheritable & ~spec->permitted)
        return -EINVAL;

    for (uint32_t i = 0; i < NGROUPS_MAX && i < spec->ngroups; i++)
        groups[i] = spec->groups[i];
    ngroups = token_normalize_groups(groups, spec->ngroups);
    if (ngroups < 0)
        return ngroups;

    issuer = cred_current_get();
    if (!issuer)
        return -ESRCH;

    /* Only a credential issuer may mint one, and only within its own P. */
    if (!cred_has_cap(issuer, CAP_CRED_ISSUE) ||
        !cap_has_all(issuer->cap_permitted, spec->permitted))
    {
        cred_put(issuer);
        klog_audit(LOG_EVENT_AUTH_DENIED, -EPERM, "cred", /* no-secret-log: no token value */
                   "token_create denied");
        return -EPERM;
    }

    /* Changing an identity needs the corresponding capability. */
    if ((spec->uid != issuer->uid || spec->euid != issuer->euid ||
         spec->suid != issuer->suid) &&
        !cred_has_cap(issuer, CAP_SETUID))
    {
        cred_put(issuer);
        return -EPERM;
    }
    if ((spec->gid != issuer->gid || spec->egid != issuer->egid ||
         spec->sgid != issuer->sgid ||
         !groups_equal(groups, (uint32_t)ngroups, issuer->groups,
                       issuer->ngroups)) &&
        !cred_has_cap(issuer, CAP_SETGID))
    {
        cred_put(issuer);
        return -EPERM;
    }

    cred = cred_prepare(issuer);
    if (!cred)
    {
        cred_put(issuer);
        return -ENOMEM;
    }
    cred->uid = spec->uid;
    cred->euid = spec->euid;
    cred->suid = spec->suid;
    cred->gid = spec->gid;
    cred->egid = spec->egid;
    cred->sgid = spec->sgid;
    memset(cred->groups, 0, sizeof(cred->groups));
    cred->ngroups = (uint8_t)ngroups;
    for (uint32_t i = 0; i < (uint32_t)ngroups; i++)
        cred->groups[i] = groups[i];
    cred_set_caps(cred, spec->permitted, spec->effective, spec->inheritable);

    object_security_init(&security, issuer->euid, issuer->egid, 0600);
    cred_put(issuer);

    object = object_create(&token_type_desc, sizeof(token_body_t), &security);
    if (!object)
    {
        cred_put(cred);
        return -ENOMEM;
    }

    tok = (token_body_t *)object_body(object);
    tok->cred = cred;
    tok->flags = flags;
    tok->expires_ns = expires_ns;
    tok->lock = (spinlock_t)SPINLOCK_INIT;
    tok->consumed = 0;
    kstat_add(KSTAT_TOKEN_LIVE, 1);

    fd = fd_install_object(object, TOKEN_ACCESS_ALL);
    if (fd < 0)
    {
        object_dereference(object);
        return fd;
    }
    return fd;
}

int token_apply(int fd)
{
    process_t *proc = current_proc();
    object_header_t *object = NULL;
    token_body_t *tok;
    cred_t *next = NULL;
    uint64_t now;
    uint32_t flags;
    int rc;

    if (!proc)
        return -ESRCH;

    rc = fd_get_object_err(fd, TOKEN_ACCESS_APPLY, &object);
    if (rc < 0)
        return rc;
    if (object->type != &token_type_desc)
    {
        object_dereference(object);
        return -EINVAL;
    }

    tok = (token_body_t *)object_body(object);
    now = time_monotonic_ns();
    spin_lock_irqsave(&tok->lock, &flags);
    if (tok->consumed)
        rc = -EACCES;
    else if (tok->expires_ns != 0 && now >= tok->expires_ns)
        rc = -EACCES;
    else
    {
        if (tok->flags & TOKEN_ONE_SHOT)
            tok->consumed = 1;
        next = cred_get(tok->cred);
        rc = next ? 0 : -ENOMEM;
    }
    spin_unlock_irqrestore(&tok->lock, flags);

    object_dereference(object);

    if (rc < 0)
    {
        klog_audit(LOG_EVENT_AUTH_DENIED, rc, "cred", /* no-secret-log: no token value */
                   "token_apply denied fd=%d", fd);
        return rc;
    }

    cred_commit(proc, next);
    return 0;
}
