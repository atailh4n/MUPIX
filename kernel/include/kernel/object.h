// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_OBJECT_H
#define KERNEL_OBJECT_H

#include <stddef.h>
#include <stdint.h>

#include <security.h>

/**
 * NT-style object manager (core).
 *
 * An object is a header followed by a type-specific body in one kmalloc
 * block.  The header carries the type, reference/handle accounting, an
 * optional weak name entry, a DAC security descriptor and a handle-rights
 * descriptor.  The body is
 * reached through object_body().
 *
 * Objects are kept alive by references only.  A name in a directory is a
 * WEAK reference: naming an object does not raise its ref_count, and
 * destroying an object unlinks its name.  Every handle owns exactly one
 * reference.  In 2.1 an object has at most one name; multiple hard links are
 * a later extension (the header has a single name_entry pointer).
 *
 * Paths are '/'-separated and relative to the root passed to object_open();
 * a leading '/' is skipped.  Component comparison is byte-exact
 * (case-sensitive).  "" or "/" opens the root itself.
 *
 * Device hotplug can mutate the namespace at runtime. Every directory
 * entry list (and every object's name_entry back pointer) is now protected
 * by one namespace spinlock inside object.c; lookups take a reference on
 * the resolved object before dropping it.  Callers never see the lock.
 */

/* Status codes (all errors are negative). */
#define OBJ_OK              0   /* success */
#define OBJ_ERR_INVALID   (-1)   /* bad argument / wrong object type */
#define OBJ_ERR_NOT_FOUND (-2)   /* no such name, or lookup cannot continue */
#define OBJ_ERR_ACCESS    (-3)   /* requested access not granted */
#define OBJ_ERR_EXISTS    (-4)   /* object already named, or name in use */
#define OBJ_ERR_NO_MEMORY (-5)   /* allocation failed / handle table full */
#define OBJ_ERR_HANDLE    (-6)   /* invalid, stale or closed handle */
#define OBJ_ERR_TOO_DEEP  (-7)   /* path exceeds OBJECT_MAX_PATH_DEPTH */

/* Maximum number of path components accepted by object_open(). */
#define OBJECT_MAX_PATH_DEPTH 32

/* Access bits.  OBJECT_ACCESS_ALL is the owner's implicit access. */
#define OBJECT_ACCESS_READ     (1u << 0)
#define OBJECT_ACCESS_WRITE    (1u << 1)
#define OBJECT_ACCESS_EXECUTE  (1u << 2)
#define OBJECT_ACCESS_DELETE   (1u << 3)
#define OBJECT_ACCESS_IPC_CALL (1u << 4)
#define OBJECT_ACCESS_IPC_SEND (1u << 5)
#define OBJECT_ACCESS_IPC_RECV (1u << 6)
#define OBJECT_ACCESS_TRANSFER (1u << 7)
#define OBJECT_ACCESS_ALL      (OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE | \
                                OBJECT_ACCESS_EXECUTE | OBJECT_ACCESS_DELETE | \
                                OBJECT_ACCESS_IPC_CALL | OBJECT_ACCESS_IPC_SEND | \
                                OBJECT_ACCESS_IPC_RECV | OBJECT_ACCESS_TRANSFER)

/* Fixed handle table capacity; slot 0 is never allocated. */
#define OBJECT_HANDLE_TABLE_CAPACITY 64

/* The invalid handle. */
#define OBJECT_HANDLE_INVALID 0u

/*
 * Handle encoding: low 16 bits are the slot index, high 16 bits are the
 * slot generation.  A handle resolves only while both match the slot, so a
 * stale handle never reaches a reused slot (until the 16-bit generation
 * wraps after 65535 reuses; widening handles is a later extension).
 */
typedef uint32_t handle_t;

#define OBJECT_HANDLE_INDEX(h)      ((uint32_t)(h) & 0xFFFFu)
#define OBJECT_HANDLE_GENERATION(h) ((uint32_t)(h) >> 16)

typedef struct object_type object_type_t;
typedef struct object_header object_header_t;
typedef struct object_name_entry object_name_entry_t;

/**
 * object_parse_fn - Continue a lookup below this object
 * @object:        the object that was just resolved
 * @remaining_path: path text after the resolved component and one '/'
 * @access:        access mask requested by the opener
 * @cred:          credential of the opener (borrowed, never stored)
 * @out_object:    receives a REFERENCED object on success
 *
 * Returns OBJ_OK (with *out_object referenced) or a negative status.
 */
typedef int (*object_parse_fn)(object_header_t *object,
                               const char *remaining_path,
                               uint32_t access,
                               const cred_t *cred,
                               object_header_t **out_object);

/**
 * object_destroy_fn - Type-specific cleanup, called at ref_count == 0
 * @object: object whose body should be released
 *
 * The object manager unlinks the name and frees the header/body block
 * afterwards; this callback only cleans the body's own resources.
 */
typedef void (*object_destroy_fn)(object_header_t *object);

/**
 * object_handle_event_fn - Per-handle lifecycle notification
 * @object:         the object the handle refers to
 * @granted_access: access mask stored in that handle's slot
 *
 * Optional.  Called AFTER a handle has been installed (insert, dup, dup2,
 * fork) and BEFORE a handle's reference is dropped (close, dup2 replace,
 * table destroy), so the object is still alive in both directions.
 *
 * A type whose handles play different roles distinguished by their grant
 * uses this to count them: the pipe (kernel/ipc/pipe.c) counts its read
 * (grant READ) and write (grant WRITE) ends this way, and marks an end
 * closed when its last handle goes away -- even across dup and fork.
 */
typedef void (*object_handle_event_fn)(object_header_t *object,
                                       uint32_t granted_access);

/** A static type descriptor, registered once. */
struct object_type {
    const char *name;
    object_parse_fn parse;     /* NULL if the type cannot contain a path */
    object_destroy_fn destroy; /* NULL if there is nothing to clean */
    object_handle_event_fn handle_add;    /* NULL if the type does not care */
    object_handle_event_fn handle_remove; /* NULL if the type does not care */
};

/**
 * Object header.  The type-specific body follows in the same allocation;
 * use object_body() rather than pointer arithmetic.
 *
 * @security is the DAC descriptor every node type carries (Auth-A A4):
 * owner uid/gid, permission bits and the optional ACL.  The handle-rights
 * grant is computed from it at open time (security_check); there is no
 * separate numeric owner/mode field.  An ACL in @security is owned by the
 * header and released by the object manager at destruction.
 */
struct object_header {
    object_type_t *type;
    uint32_t ref_count;
    uint32_t handle_count;             /* informational */
    object_name_entry_t *name_entry;   /* NULL if unnamed */
    object_security_t security;
};

/**
 * Directory entry binding a name to an object.  The directory owns the
 * entry; the entry does NOT reference the object.  prev_link points at the
 * pointer that refers to this entry (&dir->entries or &sibling->next), so
 * unlinking is O(1).
 */
struct object_name_entry {
    char *name;
    object_header_t *object;
    object_name_entry_t *next;
    object_name_entry_t **prev_link;
    object_header_t *parent_dir;
};

/** One handle table slot. */
typedef struct object_handle_slot {
    object_header_t *object;   /* NULL when the slot is free */
    uint32_t granted_access;   /* access computed once at open */
    uint32_t generation;       /* 1-based; bumped on every close */
} object_handle_slot_t;

/** Standalone fixed-capacity handle table (not wired into tasks in 2.1). */
typedef struct object_handle_table {
    object_handle_slot_t slots[OBJECT_HANDLE_TABLE_CAPACITY];
    uint32_t count;
} object_handle_table_t;

/**
 * object_init - Register built-in types and create the root directory
 *
 * Creates the unnamed root object, kept alive by one global reference.
 * Returns OBJ_OK or OBJ_ERR_NO_MEMORY.
 */
int object_init(void);

/** object_root - Return the global root object (borrowed). */
object_header_t *object_root(void);

/**
 * object_directory_create - Create an empty directory object
 * @security: copied; NULL means owner 0/0 with mode 0777
 *
 * Directories are the containers of the object namespace (the root is
 * one).  Subsystems that publish their own objects under a name -- the
 * device manager's /devices -- create their directory here instead of
 * reaching into the directory type's private body.
 *
 * Returns an object with ref_count == 1, or NULL on OOM.
 */
object_header_t *object_directory_create(const object_security_t *security);

/**
 * object_create - Allocate an object with a zeroed body
 * @type:      static type descriptor
 * @body_size: bytes for the type-specific body
 * @security:  copied; NULL means owner 0/0 with mode 0777
 *
 * Returns with ref_count == 1, handle_count == 0, unnamed.  NULL on OOM.
 */
object_header_t *object_create(object_type_t *type, size_t body_size,
                               const object_security_t *security);

/** object_body - Pointer to the type-specific body (NULL for NULL). */
void *object_body(object_header_t *object);

/** object_reference - Add one reference. */
void object_reference(object_header_t *object);

/**
 * object_try_reference - Conditionally add a reference if ref_count > 0
 *
 * Safe to call under a subsystem lock holding a non-owning back-pointer
 * cleared in type->destroy(): returns 1 with an added reference if alive,
 * or 0 if destruction has already begun (ref_count == 0).
 */
static inline int object_try_reference(object_header_t *object)
{
    uint32_t cur;

    if (!object)
        return 0;
    cur = __atomic_load_n(&object->ref_count, __ATOMIC_ACQUIRE);
    while (cur > 0)
    {
        if (__atomic_compare_exchange_n(&object->ref_count, &cur, cur + 1u,
                                        1, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE))
            return 1;
    }
    return 0;
}

/**
 * object_dereference - Drop one reference
 *
 * At zero: unlink the name entry, call type->destroy(), then free the
 * object block.
 */
void object_dereference(object_header_t *object);

/**
 * object_insert - Name an object inside a directory (weak reference)
 * @object: object to name
 * @dir:    directory object
 * @name:   non-empty, byte-exact name
 *
 * Returns OBJ_OK, OBJ_ERR_INVALID, OBJ_ERR_EXISTS or OBJ_ERR_NO_MEMORY.
 */
int object_insert(object_header_t *object, object_header_t *dir,
                  const char *name);

/**
 * object_remove - Make an object temporary by unlinking its name
 *
 * Returns OBJ_OK, OBJ_ERR_INVALID or OBJ_ERR_NOT_FOUND (already unnamed).
 */
int object_remove(object_header_t *object);

/**
 * object_find - Resolve one exact name below @dir
 * @dir:  directory to search
 * @name: non-empty, byte-exact name (no path separators are interpreted)
 *
 * Returns a REFERENCED object (the caller must object_dereference it) or
 * NULL when the name is not there.  Safe against concurrent naming and
 * unlinking: the reference is taken while the namespace is locked, so the
 * result cannot be destroyed under the caller.
 */
object_header_t *object_find(object_header_t *dir, const char *name);

/**
 * object_open - Resolve @path and install a handle
 * @root:         directory to resolve against
 * @path:         '/' separated, leading '/' skipped, "" == root
 * @access:       requested access mask
 * @cred:         opener credential (borrowed; DAC is checked against it)
 * @table:        handle table
 * @out_handle:   receives the new handle on success
 * @out_granted:  optional, receives the granted access mask
 *
 * Access is computed once here with security_check() over the object's
 * object_security_t: the requested OBJECT_ACCESS_* bits are mapped to Unix
 * R/W/X and checked against @cred (capabilities included).  On failure the
 * table and all refcounts are unchanged (returns OBJ_ERR_INVALID,
 * OBJ_ERR_TOO_DEEP, OBJ_ERR_NOT_FOUND, OBJ_ERR_ACCESS or
 * OBJ_ERR_NO_MEMORY).
 */
int object_open(object_header_t *root, const char *path, uint32_t access,
                const cred_t *cred, object_handle_table_t *table,
                handle_t *out_handle, uint32_t *out_granted);

/**
 * object_insert_handle - Install an already-resolved object into a table
 * @object:        object to install (must be referenced by the caller)
 * @access:        access mask requested by the opener
 * @cred:          opener credential (borrowed)
 * @table:         destination handle table
 * @out_handle:    receives the new handle on success
 * @out_granted:   optional, receives the granted access mask
 *
 * Like the second half of object_open(), but for an object that was not
 * reached through the namespace (e.g. a file object created by a
 * filesystem).  The DAC check is the same security_check() call.
 *
 * On success the table takes ownership of ONE reference on @object.  On
 * failure nothing is inserted and the caller still owns its reference
 * (returns OBJ_ERR_INVALID, OBJ_ERR_ACCESS or OBJ_ERR_NO_MEMORY).
 */
int object_insert_handle(object_header_t *object, uint32_t access,
                         const cred_t *cred, object_handle_table_t *table,
                         handle_t *out_handle, uint32_t *out_granted);

/**
 * object_from_handle - Resolve a handle to a borrowed object
 * @access: requested mask; must be a subset of the mask stored at open
 *
 * Returns NULL for an invalid/stale handle or insufficient access.  No
 * reference is added.
 */
object_header_t *object_from_handle(object_handle_table_t *table,
                                    handle_t handle, uint32_t access);

/**
 * object_handle_lookup - Resolve a handle to its object AND granted access
 * @out_object: receives the borrowed object (no reference is added)
 * @out_granted: receives the access mask computed when the handle was made
 *
 * Used by capability transfer: the sender's granted access is copied to
 * the receiver unchanged.  Returns OBJ_OK or OBJ_ERR_HANDLE.
 */
int object_handle_lookup(object_handle_table_t *table, handle_t handle,
                         object_header_t **out_object, uint32_t *out_granted);

/**
 * object_handle_insert_granted - Install a handle with an existing grant
 * @object:         object to install (the caller owns one reference)
 * @granted_access: access mask the capability already carries
 * @out_handle:     receives the new handle on success
 *
 * This is capability transfer, not opening: the object was already
 * reachable by the sender under @granted_access, so no owner/mode check is
 * performed here -- repeating it would only be able to REDUCE the grant.
 * The receiver gets exactly the sender's mask (no amplification, and no
 * reduction in this stage either).  On success the table takes ownership of
 * ONE reference on @object; on failure the caller keeps its reference.
 *
 * Returns OBJ_OK or OBJ_ERR_INVALID / OBJ_ERR_NO_MEMORY.
 */
int object_handle_insert_granted(object_handle_table_t *table,
                                 object_header_t *object,
                                 uint32_t granted_access,
                                 handle_t *out_handle);

/**
 * object_handle_restrict - Derive a handle with fewer rights
 * @table:       table holding @handle
 * @handle:      capability to restrict
 * @mask:        bits to keep; new_granted = old_granted & mask
 * @out_handle:  receives the new handle on success
 *
 * @mask can only remove rights: any bit the handle does not already hold
 * is silently ignored (an addition is impossible).  The original handle
 * is unchanged; the new slot references the same object with the reduced
 * grant, so transferring it over IPC transfers the restriction too.
 *
 * Returns OBJ_OK, OBJ_ERR_HANDLE (invalid/stale source) or
 * OBJ_ERR_NO_MEMORY (table full).
 */
int object_handle_restrict(object_handle_table_t *table, handle_t handle,
                           uint32_t mask, handle_t *out_handle);

/**
 * object_close - Close a handle
 *
 * Clears the slot, bumps its generation and drops the handle's reference.
 * Returns OBJ_OK or OBJ_ERR_HANDLE.
 */
int object_close(object_handle_table_t *table, handle_t handle);

/**
 * object_close_detach - Detach a handle slot without running callbacks/free
 *
 * Clears the slot and decrements handle_count so the caller may release its
 * table lock before calling object_close_finish().  Returns OBJ_OK or
 * OBJ_ERR_HANDLE.
 */
int object_close_detach(object_handle_table_t *table, handle_t handle,
                        object_header_t **out_object, uint32_t *out_granted);

/**
 * object_close_finish - Complete a close begun by object_close_detach()
 *
 * Runs type->handle_remove (if any) and drops the handle's reference.  Must
 * be called without holding the table lock.
 */
void object_close_finish(object_header_t *object, uint32_t granted);

/**
 * object_handle_duplicate - Copy a handle into another table
 * @src_table:  table holding @src_handle
 * @src_handle: handle to copy
 * @dst_table:  destination table
 * @dst_handle: receives the new handle on success
 *
 * Resolves @src_handle, adds one reference to its object and installs it
 * in @dst_table with the same granted access (fork inherits descriptors
 * this way).  The two handles are independent slots sharing one object.
 *
 * Returns OBJ_OK, OBJ_ERR_HANDLE (invalid/stale source) or
 * OBJ_ERR_NO_MEMORY (destination full).  On failure the source table and
 * the object's reference count are unchanged.
 */
int object_handle_duplicate(object_handle_table_t *src_table,
                            handle_t src_handle,
                            object_handle_table_t *dst_table,
                            handle_t *dst_handle);

/**
 * object_handle_dup - Duplicate a handle inside its own table
 * @table:      table holding @handle
 * @handle:     handle to duplicate
 * @out_handle: receives the new handle on success
 *
 * Installs the same object with the same granted access in the lowest free
 * slot.  The two handles are independent slots sharing one object (and,
 * for a file, one vfs_file offset), exactly like POSIX dup(2).  The
 * existing generation encoding is preserved: the new slot's current
 * generation is used.
 *
 * Returns OBJ_OK, OBJ_ERR_HANDLE (invalid/stale source) or
 * OBJ_ERR_NO_MEMORY (table full).
 */
int object_handle_dup(object_handle_table_t *table, handle_t handle,
                      handle_t *out_handle);

/**
 * object_handle_dup_from - Like object_handle_dup, but slot >= @min_slot
 * @min_slot: lowest slot index the new handle may use (1-based)
 *
 * This is F_DUPFD: the caller asks for the lowest free descriptor at or
 * above a number.  Values below 1 are clamped to 1.
 */
int object_handle_dup_from(object_handle_table_t *table, handle_t handle,
                           uint32_t min_slot, handle_t *out_handle);

/**
 * object_handle_dup_to - Duplicate @handle into a specific slot
 * @table:      table holding @handle
 * @handle:     source handle
 * @target:     handle whose LOW 16 BITS select the destination slot
 * @out_handle: receives the installed handle on success
 *
 * This is dup2(2): if the destination slot is occupied it is closed first
 * (bumping its generation, running the type's handle_remove hook), then
 * the duplicate is installed there with the slot's current generation.
 * The generation encoded in @target is ignored -- only its slot index
 * matters.  If @target selects the source's own slot, nothing changes and
 * @out_handle is the source handle.
 *
 * Returns OBJ_OK, OBJ_ERR_HANDLE (bad source or slot) or a close error.
 */
int object_handle_dup_to(object_handle_table_t *table, handle_t handle,
                         handle_t target, handle_t *out_handle);

/**
 * object_handle_table_duplicate - Duplicate every handle from src into dst
 * @src: initialized source table
 * @dst: initialized, empty destination table
 *
 * Used by fork: every descriptor is copied with a new reference.  On
 * failure the destination may hold some copied handles; the caller must
 * destroy it (object_handle_table_destroy drops them all).
 *
 * Returns OBJ_OK or a negative status.
 */
int object_handle_table_duplicate(object_handle_table_t *src,
                                  object_handle_table_t *dst);

/** object_handle_table_init - Zero a table and set generations to 1. */
void object_handle_table_init(object_handle_table_t *table);

/**
 * object_handle_table_destroy - Close every handle, then zero the table
 *
 * Each object held by the table is released exactly once.  The table must
 * be initialized before reuse.
 */
void object_handle_table_destroy(object_handle_table_t *table);

/** object_directory_type - The built-in directory type descriptor. */
object_type_t *object_directory_type(void);

#endif /* KERNEL_OBJECT_H */
