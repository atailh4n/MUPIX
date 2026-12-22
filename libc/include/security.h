// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef MUPIX_SECURITY_H
#define MUPIX_SECURITY_H

#include <cred.h>
#include <stdint.h>

/*
 * Security model: object security descriptors, ACLs and the one access
 * check (Auth-A §3.2/§3.4-3.6).
 *
 * This header is shared by the kernel and userland (libsec is just the libc
 * build of libc/src/security.c).  An object_security_t is the DAC metadata
 * every inode, object-manager node and endpoint carries:
 *
 *     owner uid, owner gid, permission bits, optional ACL
 *
 * The ACL is immutable once published and reference counted; an update is
 * copy-on-write (acl_clone() a private copy, edit it, publish it).
 */

/* Maximum entries an ACL can hold (K9). */
#define ACL_MAX_ENTRIES 32

/* ACL entry tags, POSIX draft order (numeric value is the sort order). */
#define ACL_USER_OBJ  0x01u
#define ACL_USER      0x02u
#define ACL_GROUP_OBJ 0x04u
#define ACL_GROUP     0x08u
#define ACL_MASK      0x10u
#define ACL_OTHER     0x20u

/* ACL permissions: the Unix rwx bits. */
#define ACL_READ  0x04u
#define ACL_WRITE 0x02u
#define ACL_EXEC  0x01u
#define ACL_PERM_MASK (ACL_READ | ACL_WRITE | ACL_EXEC)

typedef struct acl_entry {
    uint8_t tag;   /* ACL_* */
    uint8_t perm;  /* ACL_READ|ACL_WRITE|ACL_EXEC */
    uint32_t qual; /* uid for ACL_USER, gid for ACL_GROUP, 0 otherwise */
} acl_entry_t;

typedef struct acl {
    unsigned int refcnt; /* atomic: published ACLs are shared */
    uint8_t n;
    acl_entry_t e[ACL_MAX_ENTRIES];
} acl_t;

typedef struct object_security {
    uid_t owner_uid;
    gid_t owner_gid;
    uint16_t mode; /* 07777: permission bits plus set-uid/set-gid/sticky */
    acl_t *acl;    /* NULL = no ACL; otherwise a reference this struct owns */
} object_security_t;

/* ------------------------------------------------------------------ */
/* ACL references and updates                                          */
/* ------------------------------------------------------------------ */

/* A new empty (invalid until filled) ACL with refcnt 1, or NULL on OOM. */
acl_t *acl_alloc(void);

/* Take a reference; returns @acl (NULL stays NULL). */
acl_t *acl_get(acl_t *acl);

/* Drop a reference; the last one frees the ACL and its kstat counter. */
void acl_put(acl_t *acl);

/*
 * Copy-on-write: a private, mutable copy (refcnt 1) of @acl, or NULL on OOM
 * or NULL input.  The published original is never modified.
 */
acl_t *acl_clone(const acl_t *acl);

/*
 * Validate a complete ACL: exactly one USER_OBJ, GROUP_OBJ and OTHER; a MASK
 * exactly when named USER/GROUP entries exist; no duplicate (tag, qual);
 * entries in canonical order; every perm within ACL_PERM_MASK.
 * Returns 0 or -EINVAL.
 */
int acl_validate(const acl_t *acl);

/*
 * Insert or replace one entry in a private ACL (a cloned one).
 * Returns 0, -EINVAL for a bad tag/perm/qualifier, or -ENOSPC.
 */
int acl_set_entry(acl_t *acl, uint8_t tag, uint32_t qual, uint8_t perm);

/* Remove one entry; returns 0 or -ENOENT. */
int acl_delete_entry(acl_t *acl, uint8_t tag, uint32_t qual);

/*
 * Build the three-entry ACL a mode implies (USER_OBJ, GROUP_OBJ, OTHER).
 * Returns 0 with *out referenced, or a negative errno.
 */
int acl_from_mode(uint16_t mode, acl_t **out);

/*
 * Flat, fixed-width ACL representation for the ACL syscalls (ABI).  It is
 * an acl_t without the reference count: entries in canonical order plus
 * the entry count.
 */
typedef struct acl_info {
    uint32_t n;
    acl_entry_t e[ACL_MAX_ENTRIES];
} acl_info_t;

/*
 * Copy @acl into @out after validating it (acl_validate).  Returns 0 or a
 * negative errno (-EINVAL for a malformed ACL).
 */
int acl_export(const acl_t *acl, acl_info_t *out);

/*
 * Allocate a new ACL (refcnt 1) from @in and validate it.  Returns NULL on
 * OOM or a malformed entry list.
 */
acl_t *acl_import(const acl_info_t *in);
/*
 * The permission bits an ACL implies: owner = USER_OBJ, group = MASK when
 * present else GROUP_OBJ, other = OTHER.  Returns the low 0777 bits.
 */
uint16_t acl_to_mode(const acl_t *acl);

/* Like acl_to_mode(), but keep the special bits (07000) of @old_mode. */
uint16_t acl_mode_sync(const acl_t *acl, uint16_t old_mode);

/* ------------------------------------------------------------------ */
/* Object security                                                     */
/* ------------------------------------------------------------------ */

/* Fill @o with @uid/@gid, permission bits @mode and no ACL. */
void object_security_init(object_security_t *o, uid_t uid, gid_t gid,
                          uint16_t mode);

/* Drop the ACL reference and zero @o. */
void object_security_release(object_security_t *o);

/*
 * Publish @acl on @o.  Takes its own reference (the caller keeps its own);
 * pass NULL to clear.  The previous ACL is released.
 */
void object_security_set_acl(object_security_t *o, acl_t *acl);

/* Copy @src into @dst, taking a reference on the ACL. */
void object_security_copy(object_security_t *dst, const object_security_t *src);

/*
 * Apply @mode to @o's permission bits, keeping a present ACL in sync
 * (owner -> USER_OBJ, group -> MASK when the ACL has one, else GROUP_OBJ,
 * other -> OTHER) and resynchronizing the mode from the ACL.
 *
 * The caller MUST hold the lock protecting @o.  Returns the previous ACL
 * (a reference the caller releases with acl_put() after unlocking), or
 * NULL when there was none or the ACL could not be cloned.
 */
acl_t *object_security_set_mode(object_security_t *o, uint16_t mode);

/* ------------------------------------------------------------------ */
/* Access check                                                        */
/* ------------------------------------------------------------------ */

/* Requested rights (Auth-A §3.4). */
#define R_READ    1u
#define R_WRITE   2u
#define R_EXEC    4u /* file: execute; directory: search */
#define R_SETATTR 8u /* chmod, acl set/delete */

/*
 * Check @want on object @o for credential @c.
 *
 * @mnt_flags is the MS_* set of the mount the object lives on; @is_dir says
 * whether the object is a directory (the mode carries no type bits).
 *
 * The check order is fixed (K6):
 *   1. write/setattr on MS_RDONLY          -> -EROFS
 *   2. exec of a non-directory on MS_NOEXEC -> -EACCES
 *   3. setattr needs ownership or CAP_FOWNER -> -EPERM
 *   4. owner/group/other (ACL rules below)
 *   5. CAP_DAC_OVERRIDE / CAP_DAC_READ_SEARCH only when 4 denied
 *   6. otherwise                            -EACCES
 *
 * ACL algorithm: no ACL selects exactly one class from euid/egid/groups.
 * With an ACL: owner -> USER_OBJ only; else a named USER for euid -> that
 * entry only; else group class -> GROUP_OBJ and every named GROUP entry
 * matching egid or a supplementary group, each single entry masked; else
 * OTHER.  A matched class never falls back to OTHER and requested bits are
 * never OR'ed across entries.
 *
 * Returns 0 or a negative errno.
 */
int security_check(const cred_t *c, const object_security_t *o, unsigned want,
                   unsigned mnt_flags, int is_dir);

/*
 * access(2): the DAC class is chosen from the REAL uid/gid and supplementary
 * groups, while capability override still uses the effective set.
 */
int security_check_access(const cred_t *c, const object_security_t *o,
                          unsigned want, unsigned mnt_flags, int is_dir);

/*
 * chown/chgrp permission (Auth-A §3.4):
 *   - MS_RDONLY first                             -> -EROFS
 *   - a uid change needs CAP_CHOWN                 -> -EPERM
 *   - a gid change is free for the owner when the new gid is egid or a
 *     supplementary group, else it needs CAP_CHOWN -> -EPERM
 *   - changing nothing is success.
 */
int security_check_chown(const cred_t *c, const object_security_t *o,
                         uid_t new_uid, gid_t new_gid, unsigned mnt_flags);

/* Which identity a set-uid-family call changes. */
#define SEC_SETUID  0
#define SEC_SETEUID 1
#define SEC_SETGID  2
#define SEC_SETEGID 3

/*
 * POSIX.1-2017 setuid()/seteuid()/setgid()/setegid() rules.
 *
 * @c is the current credential.  @out, when not NULL, must be a private
 * mutable cred (typically from cred_prepare()) that receives the new
 * identity; it is never a new reference and must not be cred_put().  On
 * error it is left untouched.
 *
 * setuid:  CAP_SETUID -> uid = euid = suid = v; else v in {uid, suid} ->
 *          euid = v; else -EPERM.
 * seteuid: CAP_SETUID -> euid = v; else v in {uid, suid} -> euid = v.
 * setgid/setegid: the same rules over gid/egid/sgid and CAP_SETGID.
 *
 * Returns 0, -EPERM or -EINVAL (unknown @which).
 */
int security_check_setuid_family(const cred_t *c, int which, uid_t v,
                                 cred_t *out);

#endif /* MUPIX_SECURITY_H */
