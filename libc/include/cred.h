// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef MUPIX_CRED_H
#define MUPIX_CRED_H

#include <stddef.h>
#include <stdint.h>

/*
 * Credentials (Auth-A, plan 0.10 foundation task 01 §3.1).
 *
 * A cred_t is an IMMUTABLE snapshot of a process's security identity:
 * real/effective/saved ids, supplementary groups and the three capability
 * sets.  Once a cred is published (installed on a process, handed to a
 * thread or attached to an IPC message) nobody may modify it.  A change
 * is always:
 *
 *     cred_t *new = cred_prepare(current);   // private copy, refcnt 1
 *     ... edit new ...
 *     cred_commit(proc, new);                // publish, drop the old
 *
 * Every holder gets its own reference: fork/clone share the reference
 * (no copy), a syscall entry takes a snapshot with cred_get() and releases
 * it with cred_put() on exit, and an IPC message keeps the sender's cred
 * alive until the message is consumed.
 *
 * MEMORY MODEL (refcount)
 *   get: relaxed increment
 *   put: release decrement; the thread that reaches zero does an acquire
 *        fence and frees the object.
 * A freed cred is poisoned with 0xDD; a second put is a kernel bug
 * reported through cred_set_bug_hook() (panic by default, captured by
 * host tests).
 *
 * INVARIANTS
 *   cap_effective   subset of cap_permitted
 *   cap_inheritable subset of cap_permitted
 *   groups[] sorted ascending, no duplicates, ngroups <= NGROUPS_MAX
 *
 * The header is shared by the kernel and userland (libsec) exactly like
 * libc/include/errno-num.h: no kernel-only dependency may enter it.
 */

/*
 * POSIX identity types.  A future <sys/types.h> will own them; the guard
 * keeps this definition from colliding with it.
 */
#ifndef MUPIX_UID_T_DEFINED
#define MUPIX_UID_T_DEFINED
typedef uint32_t uid_t;
typedef uint32_t gid_t;
#endif

/* POSIX _POSIX_NGROUPS_MAX floor is 8; the Auth-A design fixes 32 (K9). */
#define NGROUPS_MAX 32

/*
 * File mode bits (the POSIX values) used by the exec transition.  A future
 * <sys/stat.h> will publish the familiar S_* names over these.
 */
#define MUPIX_MODE_PERM   0777u
#define MUPIX_MODE_STICKY 01000u
#define MUPIX_MODE_SETGID 02000u
#define MUPIX_MODE_SETUID 04000u

/* A capability set is a bitmask; bit N is the capability with number N. */
typedef uint64_t cap_t;

/*
 * Capability vocabulary (Auth-A §3.3, K2).
 *
 * A capability exists only when it has an enforcement point and a test.
 * The numbering is fixed for the ABI: bit 9 is CAP_MOUNT, and CAP_LAST_CAP
 * is the highest defined bit.
 *
 *   0  CAP_DAC_OVERRIDE      bypass file read/write/execute DAC
 *   1  CAP_DAC_READ_SEARCH   bypass file read and directory search DAC
 *   2  CAP_FOWNER           act on a file without owning it (chmod, ACL)
 *   3  CAP_CHOWN            change file ownership / arbitrary group
 *   4  CAP_SETUID           set any user id
 *   5  CAP_SETGID           set any group id / supplementary groups
 *   6  CAP_CRED_ISSUE       mint a credential token
 *   7  CAP_DEVICE_CLAIM     claim MMIO / port I/O / DMA / IRQ
 *   8  CAP_IPC_OWNER        bypass endpoint ownership DAC
 *   9  CAP_MOUNT            mount, umount and root_switch
 *  10  CAP_KILL             send a signal to another process
 *  11  CAP_SYSLOG           read the kernel log ring
 *  12  CAP_SYSTEM_SHUTDOWN  power off / reboot
 *  13  CAP_SERVICE_CONTROL  start/stop/restart services
 *  14  CAP_DRIVER_CONTROL   driver lifecycle control
 */
#define CAP_DAC_OVERRIDE    (1ull << 0)
#define CAP_DAC_READ_SEARCH (1ull << 1)
#define CAP_FOWNER          (1ull << 2)
#define CAP_CHOWN           (1ull << 3)
#define CAP_SETUID          (1ull << 4)
#define CAP_SETGID          (1ull << 5)
#define CAP_CRED_ISSUE      (1ull << 6)
#define CAP_DEVICE_CLAIM    (1ull << 7)
#define CAP_IPC_OWNER       (1ull << 8)
#define CAP_MOUNT           (1ull << 9)
#define CAP_KILL            (1ull << 10)
#define CAP_SYSLOG          (1ull << 11)
#define CAP_SYSTEM_SHUTDOWN (1ull << 12)
#define CAP_SERVICE_CONTROL (1ull << 13)
#define CAP_DRIVER_CONTROL  (1ull << 14)

#define CAP_LAST_CAP 14

/* Every capability the ABI defines. */
#define CAP_ALL_AUTH_A                                                        \
    (CAP_DAC_OVERRIDE | CAP_DAC_READ_SEARCH | CAP_FOWNER | CAP_CHOWN |        \
     CAP_SETUID | CAP_SETGID | CAP_CRED_ISSUE | CAP_DEVICE_CLAIM |            \
     CAP_IPC_OWNER | CAP_MOUNT | CAP_KILL | CAP_SYSLOG |                      \
     CAP_SYSTEM_SHUTDOWN | CAP_SERVICE_CONTROL | CAP_DRIVER_CONTROL)

typedef struct cred {
    unsigned int refcnt; /* atomic, see the memory model above */

    uid_t uid;  /* real */
    uid_t euid; /* effective: what access checks use */
    uid_t suid; /* saved */
    gid_t gid;
    gid_t egid;
    gid_t sgid;

    uint8_t ngroups; /* <= NGROUPS_MAX */
    gid_t groups[NGROUPS_MAX];

    cap_t cap_permitted;
    cap_t cap_effective;
    cap_t cap_inheritable;
} cred_t;

/* ------------------------------------------------------------------ */
/* Reference counting                                                 */
/* ------------------------------------------------------------------ */

/*
 * Allocate the boot identity: uid/gid 0, no groups, no capabilities.
 * Returns a cred with refcnt 1, or NULL on OOM.
 */
cred_t *cred_alloc_initial(void);

/*
 * Take a reference.  Returns @c (or NULL for NULL) so a snapshot can be
 * assigned in one expression.  A get on a freed cred is a bug: it is
 * reported and NULL is returned.
 */
cred_t *cred_get(cred_t *c);

/* Drop a reference; frees the cred when the last one goes. */
void cred_put(cred_t *c);

/*
 * Return a private, mutable copy (refcnt 1) of @c for a credential
 * change.  The published original is untouched.  NULL on OOM/NULL input.
 */
cred_t *cred_prepare(const cred_t *c);

/*
 * Publish @new on @proc (taking ownership of that reference) and drop the
 * process's old cred.  @new must be a fresh reference, typically from
 * cred_prepare(); @proc->cred_lock serializes concurrent commits.
 */
struct process;
void cred_commit(struct process *proc, cred_t *new_cred);

/*
 * Snapshot the running process's cred under its cred_lock.  Returns a
 * referenced cred (caller puts it) or NULL when there is no current
 * process.
 */
cred_t *cred_current_get(void);

/*
 * Snapshot @proc's cred under its cred_lock.  Returns a referenced cred
 * (caller puts it) or NULL.  Safe against a concurrent cred_commit() by
 * another thread of @proc; the caller must ensure @proc itself is alive.
 */
struct process;
cred_t *cred_proc_get(struct process *proc);

/* ------------------------------------------------------------------ */
/* Queries and edits                                                  */
/* ------------------------------------------------------------------ */

/* Is @gid one of the supplementary groups?  0/1 (binary search). */
static inline int cred_in_group(const cred_t *c, gid_t gid)
{
    size_t lo = 0;
    size_t hi;

    if (!c)
        return 0;

    hi = c->ngroups;
    while (lo < hi)
    {
        const size_t mid = lo + (hi - lo) / 2;

        if (c->groups[mid] == gid)
            return 1;
        if (c->groups[mid] < gid)
            lo = mid + 1;
        else
            hi = mid;
    }
    return 0;
}

/*
 * Does the effective set contain every bit of @cap?  @cap is a mask:
 * cred_has_cap(c, CAP_X) tests one capability, cred_has_cap(c, A | B)
 * requires both.  A zero mask is not a capability and returns 0.
 */
static inline int cred_has_cap(const cred_t *c, cap_t cap)
{
    if (!c || cap == 0)
        return 0;
    return (c->cap_effective & cap) == cap;
}

/*
 * Debug/test helper: 1 when every privilege of @a is also held by @b
 * (identical uid/gid triplets, groups subset, capability sets subset).
 * Used to prove that handle/token/exec transitions only ever narrow.
 */
int cred_dominated_by(const cred_t *a, const cred_t *b);

/* ------------------------------------------------------------------ */
/* User/kernel identity ABI (SYS_GETCRED)                              */
/* ------------------------------------------------------------------ */

/*
 * Fixed-width snapshot of a cred_t returned by SYS_GETCRED.  This is ABI:
 * every field is 4 or 8 bytes and the struct has no padding-sensitive hole
 * an architecture could fill differently (three uid_t, three gid_t, one
 * uint32 count, NGROUPS_MAX gid_t, three cap_t).  The kernel fills it with
 * copy_to_user, userland reads it after the wrapper returns 0.
 */
typedef struct cred_info {
    uid_t uid;
    uid_t euid;
    uid_t suid;
    gid_t gid;
    gid_t egid;
    gid_t sgid;
    uint32_t ngroups;
    gid_t groups[NGROUPS_MAX];
    cap_t cap_permitted;
    cap_t cap_effective;
    cap_t cap_inheritable;
} cred_info_t;

/* Fill @out from the published immutable cred @c (never modifies @c). */
static inline void cred_info_from_cred(cred_info_t *out, const cred_t *c)
{
    if (!out)
        return;

    if (!c)
    {
        out->uid = out->euid = out->suid = 0;
        out->gid = out->egid = out->sgid = 0;
        out->ngroups = 0;
        out->cap_permitted = out->cap_effective = out->cap_inheritable = 0;
        return;
    }

    out->uid = c->uid;
    out->euid = c->euid;
    out->suid = c->suid;
    out->gid = c->gid;
    out->egid = c->egid;
    out->sgid = c->sgid;
    out->ngroups = c->ngroups;
    for (uint32_t i = 0; i < (uint32_t)c->ngroups && i < NGROUPS_MAX; i++)
        out->groups[i] = c->groups[i];
    out->cap_permitted = c->cap_permitted;
    out->cap_effective = c->cap_effective;
    out->cap_inheritable = c->cap_inheritable;
}

/*
 * Copy a snapshot into a private mutable cred (from cred_prepare()).  The
 * capability invariants are restored (effective/inheritable subset of
 * permitted), so a malformed snapshot can never widen a set.
 */
static inline void cred_info_to_cred(const cred_info_t *in, cred_t *c)
{
    if (!in || !c)
        return;

    c->uid = in->uid;
    c->euid = in->euid;
    c->suid = in->suid;
    c->gid = in->gid;
    c->egid = in->egid;
    c->sgid = in->sgid;
    c->ngroups = (uint8_t)(in->ngroups > NGROUPS_MAX ? NGROUPS_MAX
                                                     : in->ngroups);
    for (uint32_t i = 0; i < (uint32_t)c->ngroups; i++)
        c->groups[i] = in->groups[i];
    c->cap_permitted = in->cap_permitted;
    c->cap_effective = in->cap_effective & in->cap_permitted;
    c->cap_inheritable = in->cap_inheritable & in->cap_permitted;
}

/* ------------------------------------------------------------------ */
/* Credential tokens (Auth-A §3.7)                                     */
/* ------------------------------------------------------------------ */

/*
 * A cred_spec_t is the user-visible description of a credential a token
 * will carry.  It mirrors cred_info_t (same field order and widths) but
 * names the intended capability sets: permitted, effective and
 * inheritable.  The kernel validates every invariant again; a malformed
 * spec never widens a set.
 */
typedef struct cred_spec {
    uid_t uid;
    uid_t euid;
    uid_t suid;
    gid_t gid;
    gid_t egid;
    gid_t sgid;
    uint32_t ngroups;
    gid_t groups[NGROUPS_MAX];
    cap_t permitted;
    cap_t effective;
    cap_t inheritable;
} cred_spec_t;

/* Token creation flags. */
#define TOKEN_ONE_SHOT (1u << 0) /* the first token_apply consumes the token */

/*
 * Handle rights of a token object.  They live in the same granted-access
 * word as OBJECT_ACCESS_*, above every object access bit, and only ever
 * narrow when the handle is restricted or transferred over IPC.
 */
#define TOKEN_ACCESS_APPLY (1u << 8) /* token_apply on this handle */
#define TOKEN_ACCESS_DUP   (1u << 9) /* duplicate/transfer the handle */
#define TOKEN_ACCESS_ALL   (TOKEN_ACCESS_APPLY | TOKEN_ACCESS_DUP)

/* Fill @out from a published cred (convenience for policy code). */
static inline void cred_spec_from_cred(cred_spec_t *out, const cred_t *c)
{
    if (!out)
        return;

    if (!c)
    {
        out->uid = out->euid = out->suid = 0;
        out->gid = out->egid = out->sgid = 0;
        out->ngroups = 0;
        out->permitted = out->effective = out->inheritable = 0;
        return;
    }

    out->uid = c->uid;
    out->euid = c->euid;
    out->suid = c->suid;
    out->gid = c->gid;
    out->egid = c->egid;
    out->sgid = c->sgid;
    out->ngroups = c->ngroups;
    for (uint32_t i = 0; i < (uint32_t)c->ngroups && i < NGROUPS_MAX; i++)
        out->groups[i] = c->groups[i];
    out->permitted = c->cap_permitted;
    out->effective = c->cap_effective;
    out->inheritable = c->cap_inheritable;
}

/* ------------------------------------------------------------------ */
/* Capability set algebra (Auth-A §3.3, K3)                            */
/* ------------------------------------------------------------------ */

/* Both helpers only ever remove bits from the first set. */
static inline cap_t cap_intersect(cap_t set, cap_t mask)
{
    return set & mask;
}

static inline cap_t cap_clear(cap_t set, cap_t mask)
{
    return set & ~mask;
}

/* 1 when @set contains every bit of @mask (an empty mask is vacuously held). */
static inline int cap_has_all(cap_t set, cap_t mask)
{
    return (set & mask) == mask;
}

/* The three capability sets after one exec. */
typedef struct cap_exec_state {
    cap_t permitted;
    cap_t effective;
    cap_t inheritable;
} cap_exec_state_t;

/*
 * exec capability transition (K3): P' = P ∩ I, E' = P', I' = I.
 *
 * The default inheritable set is empty, so an ordinary exec drops every
 * capability; a process can only carry one across exec by first putting it
 * in the inheritable set.  No operation here can add a bit that the old
 * permitted set did not already hold.
 */
static inline cap_exec_state_t cap_exec_transition(cap_t permitted,
                                                   cap_t inheritable)
{
    cap_exec_state_t next;

    next.permitted = permitted & inheritable;
    next.effective = next.permitted;
    next.inheritable = inheritable;
    return next;
}

/*
 * Replace the supplementary groups with a sorted, duplicate-free copy of
 * @groups (0..NGROUPS_MAX entries).  Returns 0 or -EINVAL.
 */
int cred_set_groups(cred_t *c, const gid_t *groups, size_t n);

/*
 * Replace the capability sets.  effective and inheritable are intersected
 * with @permitted so the invariants always hold.
 */
void cred_set_caps(cred_t *c, cap_t permitted, cap_t effective,
                   cap_t inheritable);

/*
 * Drop capabilities: each mask names bits to REMOVE from its set.  There is
 * no way to add a bit.  Returns 0 or -EINVAL for a NULL cred.
 */
int cred_cap_drop(cred_t *c, cap_t permitted_mask, cap_t effective_mask,
                  cap_t inheritable_mask);

/*
 * Set the inheritable set to @mask, bounded by permitted (a bit that is
 * not permitted can never become inheritable).  Returns 0 or -EINVAL.
 */
int cred_cap_set_inheritable(cred_t *c, cap_t mask);

/*
 * Build the credential for an exec'd image (K3 set algebra, K4 set-uid/gid).
 *
 * @old        credential of the process before exec (not modified)
 * @file_uid   owner of the executable
 * @file_gid   owning group of the executable
 * @file_mode  the executable's permission bits (07777; S_ISUID/S_ISGID used)
 * @mnt_flags  mount flags of the filesystem holding the executable (MS_*)
 *
 * Capabilities always transition as P' = P ∩ I, E' = P', I' = I.  When the
 * mount is not MS_NOSUID, a set-uid bit makes euid = suid = @file_uid and a
 * set-gid bit makes egid = sgid = @file_gid; capabilities are not affected
 * by the set-uid/gid bits.  Returns a new reference (refcnt 1) or NULL on
 * allocation failure.
 */
cred_t *cred_exec_prepare(const cred_t *old, uid_t file_uid, gid_t file_gid,
                          uint16_t file_mode, uint32_t mnt_flags);

/* ------------------------------------------------------------------ */
/* Bug reporting                                                      */
/* ------------------------------------------------------------------ */

/*
 * A double put or an over-count is a kernel bug.  The default hook
 * panics; host tests install their own to capture it.  Set the hook once,
 * before any concurrent use.
 */
typedef void (*cred_bug_hook_t)(const char *reason);
void cred_set_bug_hook(cred_bug_hook_t hook);

#endif /* MUPIX_CRED_H */
