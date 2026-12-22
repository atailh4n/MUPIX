// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/object.h>
#include <kernel/audit.h>
#include <kernel/errno.h>
#include <kernel/kmalloc.h>
#include <kernel/panic.h>
#include <arch/spinlock.h>
#include <string.h>

/**
 * Object manager core.
 *
 * Generic kernel code: no console output, and no allocation other than
 * kmalloc/kfree.  The only architecture header is the spinlock, because
 * the namespace is mutable at run time now (see NAMESPACE LOCKING below).
 *
 * NAMESPACE LOCKING
 *   One global spinlock protects every directory entry list and every
 *   object->name_entry back pointer.  It is taken by:
 *
 *     - object_insert / object_remove (naming and unlinking),
 *     - object_find and the directory walk of object_lookup (find an
 *       entry and take a reference on its object in one critical
 *       section),
 *     - the last-reference path of object_dereference (unlink the weak
 *       name) and directory_destroy (free the entries).
 *
 *   A lookup never holds the lock while recursing into a type's parse
 *   method: it references the resolved object, drops the lock and then
 *   continues, so a nested directory lookup can take the lock again.
 *
 *   The last reference is special: ref_count is decremented to zero under
 *   the lock (CAS), so a concurrent lookup either references the object
 *   first (and the CAS fails, retrying) or sees the name already unlinked.
 *   Without that, a lookup could resurrect an object whose destroy path
 *   had already started.  Never call object_dereference while holding the
 *   namespace lock.
 */

/** Body of a directory object: head of its name-entry list. */
typedef struct object_directory {
    object_name_entry_t *entries;
} object_directory_t;

static int directory_parse(object_header_t *object, const char *remaining_path,
                           uint32_t access, const cred_t *cred,
                           object_header_t **out_object);
static void directory_destroy(object_header_t *object);

static object_type_t directory_object_type = {
    .name = "directory",
    .parse = directory_parse,
    .destroy = directory_destroy,
};

static object_header_t *root_object = NULL;
static int object_manager_initialized = 0;

/* Protects every directory entry list and every object->name_entry. */
static spinlock_t namespace_lock = SPINLOCK_INIT;

/* ------------------------------------------------------------------ */
/* Header/body layout                                                  */
/* ------------------------------------------------------------------ */

/* Keep the body aligned for any type, on i386 and on the host. */
static size_t object_header_block_size(void)
{
    const size_t align = sizeof(void *);
    return (sizeof(object_header_t) + align - 1) & ~(align - 1);
}

void *object_body(object_header_t *object)
{
    if (!object)
        return NULL;
    return (void *)((uint8_t *)object + object_header_block_size());
}

/* ------------------------------------------------------------------ */
/* References                                                          */
/* ------------------------------------------------------------------ */

/*
 * O(1) unlink of an object's name entry, then free it.
 * The caller holds namespace_lock.
 */
static void object_unlink_name_locked(object_header_t *object)
{
    object_name_entry_t *entry = object->name_entry;

    if (!entry)
        return;

    *entry->prev_link = entry->next;
    if (entry->next)
        entry->next->prev_link = entry->prev_link;

    object->name_entry = NULL;
    entry->object = NULL;
    entry->parent_dir = NULL;
    kfree(entry->name);
    kfree(entry);
}

/*
 * ref_count and handle_count are updated atomically: forked processes on
 * different CPUs hold handles to the same object, so a plain ++/-- would
 * lose updates.  Only the thread whose decrement reaches zero destroys.
 *
 * The final 1 -> 0 transition is done under namespace_lock so a concurrent
 * lookup cannot take a reference on an object that is already being
 * destroyed (see the file comment).
 */
void object_reference(object_header_t *object)
{
    if (!object)
        return;

    const uint32_t old =
        __atomic_add_fetch(&object->ref_count, 1, __ATOMIC_RELAXED);
    if (old == 0 || old == (uint32_t)-1)
        panic("object: ref_count overflow");
}

void object_dereference(object_header_t *object)
{
    if (!object)
        return;

    for (;;)
    {
        uint32_t current =
            __atomic_load_n(&object->ref_count, __ATOMIC_ACQUIRE);

        if (current == 0)
            panic("object: ref_count underflow");

        if (current > 1)
        {
            if (__atomic_compare_exchange_n(&object->ref_count, &current,
                                            current - 1, 0,
                                            __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE))
                return;
            continue;
        }

        /*
         * Last reference.  Serialize with lookups: they hold the same lock
         * while they find an entry and reference its object, so either
         * they win (ref_count becomes 2 and this CAS fails) or the name is
         * unlinked before they can see it.
         */
        uint32_t flags;
        spin_lock_irqsave(&namespace_lock, &flags);
        current = 1;
        if (__atomic_compare_exchange_n(&object->ref_count, &current, 0,
                                        0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE))
        {
            /* A name never keeps an object alive; drop it first. */
            if (object->name_entry)
                object_unlink_name_locked(object);
            spin_unlock_irqrestore(&namespace_lock, flags);

            if (object->type && object->type->destroy)
                object->type->destroy(object);

            object_security_release(&object->security);
            kfree(object);
            return;
        }
        spin_unlock_irqrestore(&namespace_lock, flags);
        /* Somebody referenced it while we waited: retry the decrement. */
    }
}

/* ------------------------------------------------------------------ */
/* Creation and naming                                                 */
/* ------------------------------------------------------------------ */

object_header_t *object_create(object_type_t *type, size_t body_size,
                               const object_security_t *security)
{
    const size_t header_size = object_header_block_size();

    if (!type)
        return NULL;
    if (body_size > (size_t)-1 - header_size)
        return NULL;

    object_header_t *object = kmalloc(header_size + body_size);
    if (!object)
        return NULL;

    memset(object, 0, header_size + body_size);
    object->type = type;
    object->ref_count = 1;
    object->handle_count = 0;
    object->name_entry = NULL;

    /*
     * DAC descriptor.  A subsystem that knows the object's policy passes
     * one; the default is the boot identity owning a world-writable node
     * (mode 0777), which never grants anything by itself because every open
     * still goes through security_check().
     */
    if (security)
        object_security_copy(&object->security, security);
    else
        object_security_init(&object->security, 0, 0, 0777);

    return object;
}

static object_name_entry_t *directory_find_entry(object_header_t *dir,
                                                 const char *name, size_t len)
{
    object_directory_t *directory = object_body(dir);

    for (object_name_entry_t *entry = directory->entries; entry;
         entry = entry->next) {
        if (strlen(entry->name) == len && memcmp(entry->name, name, len) == 0)
            return entry;
    }

    return NULL;
}

int object_insert(object_header_t *object, object_header_t *dir,
                  const char *name)
{
    if (!object || !dir || !name || name[0] == '\0')
        return OBJ_ERR_INVALID;
    if (dir->type != &directory_object_type)
        return OBJ_ERR_INVALID;

    const size_t len = strlen(name);

    /* Allocate before taking the lock: kmalloc is not part of the plan. */
    object_name_entry_t *entry = kmalloc(sizeof(*entry));
    if (!entry)
        return OBJ_ERR_NO_MEMORY;

    char *copy = kmalloc(len + 1);
    if (!copy) {
        kfree(entry);
        return OBJ_ERR_NO_MEMORY;
    }
    memcpy(copy, name, len + 1);

    uint32_t flags;
    spin_lock_irqsave(&namespace_lock, &flags);

    /* One name per object in 2.1; hard links are a later extension. */
    if (object->name_entry || directory_find_entry(dir, name, len)) {
        spin_unlock_irqrestore(&namespace_lock, flags);
        kfree(copy);
        kfree(entry);
        return OBJ_ERR_EXISTS;
    }

    object_directory_t *directory = object_body(dir);
    entry->name = copy;
    entry->object = object;
    entry->parent_dir = dir;
    entry->prev_link = &directory->entries;
    entry->next = directory->entries;
    if (directory->entries)
        directory->entries->prev_link = &entry->next;
    directory->entries = entry;

    /* Weak name: no object_reference() here, by design. */
    object->name_entry = entry;

    spin_unlock_irqrestore(&namespace_lock, flags);
    return OBJ_OK;
}

int object_remove(object_header_t *object)
{
    uint32_t flags;

    if (!object)
        return OBJ_ERR_INVALID;

    spin_lock_irqsave(&namespace_lock, &flags);
    if (!object->name_entry) {
        spin_unlock_irqrestore(&namespace_lock, flags);
        return OBJ_ERR_NOT_FOUND;
    }
    object_unlink_name_locked(object);
    spin_unlock_irqrestore(&namespace_lock, flags);
    return OBJ_OK;
}

object_header_t *object_find(object_header_t *dir, const char *name)
{
    object_header_t *found = NULL;
    uint32_t flags;

    if (!dir || dir->type != &directory_object_type || !name || !name[0])
        return NULL;

    spin_lock_irqsave(&namespace_lock, &flags);
    object_name_entry_t *entry = directory_find_entry(dir, name, strlen(name));
    if (entry) {
        found = entry->object;
        object_reference(found);
    }
    spin_unlock_irqrestore(&namespace_lock, flags);
    return found;
}

/* ------------------------------------------------------------------ */
/* Directory type                                                      */
/* ------------------------------------------------------------------ */

/* Resolve a relative path below @dir; the result is referenced. */
static int object_lookup(object_header_t *dir, const char *path,
                         uint32_t access, const cred_t *cred,
                         object_header_t **out_object)
{
    if (!dir || !path || !out_object)
        return OBJ_ERR_INVALID;
    if (dir->type != &directory_object_type)
        return OBJ_ERR_INVALID;

    while (*path == '/')
        path++;

    if (*path == '\0') {
        object_reference(dir);
        *out_object = dir;
        return OBJ_OK;
    }

    const char *component = path;
    size_t len = 0;
    while (component[len] != '\0' && component[len] != '/')
        len++;

    /*
     * Find the entry and take a reference in one critical section: after
     * the unlock the entry may be unlinked, but the referenced object
     * stays alive until we drop it again.
     */
    object_header_t *found;
    uint32_t flags;

    spin_lock_irqsave(&namespace_lock, &flags);
    object_name_entry_t *entry = directory_find_entry(dir, component, len);
    found = entry ? entry->object : NULL;
    if (found)
        object_reference(found);
    spin_unlock_irqrestore(&namespace_lock, flags);

    if (!found)
        return OBJ_ERR_NOT_FOUND;

    const char *remaining = component + len;
    if (*remaining == '/')
        remaining++;

    /* Trailing slash (or nothing left): the component itself is the target. */
    if (*remaining == '\0') {
        *out_object = found;
        return OBJ_OK;
    }

    /* Let the resolved object's type consume the rest of the path.  The
     * lock is not held across parse (it may look up again), so drop the
     * reference the lookup took once the type is done with the object. */
    int status;
    if (!found->type->parse)
        status = OBJ_ERR_NOT_FOUND;
    else
        status = found->type->parse(found, remaining, access, cred,
                                    out_object);
    object_dereference(found);
    return status;
}

static int directory_parse(object_header_t *object, const char *remaining_path,
                           uint32_t access, const cred_t *cred,
                           object_header_t **out_object)
{
    return object_lookup(object, remaining_path, access, cred, out_object);
}

static void directory_destroy(object_header_t *object)
{
    object_directory_t *directory = object_body(object);
    uint32_t flags;

    /*
     * The directory is at ref_count == 0, so no lookup can be walking it,
     * but a child object's own destroy path may be unlinking an entry
     * concurrently.  Detach the list under the namespace lock.
     */
    spin_lock_irqsave(&namespace_lock, &flags);
    object_name_entry_t *entry = directory->entries;
    directory->entries = NULL;

    while (entry) {
        object_name_entry_t *next = entry->next;

        /* Keep the object's back pointer consistent with the unlink. */
        if (entry->object && entry->object->name_entry == entry)
            entry->object->name_entry = NULL;

        kfree(entry->name);
        kfree(entry);
        entry = next;
    }
    spin_unlock_irqrestore(&namespace_lock, flags);
}

/* ------------------------------------------------------------------ */
/* Handle table                                                        */
/* ------------------------------------------------------------------ */

static handle_t handle_encode(uint32_t index, uint32_t generation)
{
    return (handle_t)(((generation & 0xFFFFu) << 16) | (index & 0xFFFFu));
}

static object_handle_slot_t *handle_resolve(object_handle_table_t *table,
                                            handle_t handle)
{
    if (!table || handle == OBJECT_HANDLE_INVALID)
        return NULL;

    const uint32_t index = OBJECT_HANDLE_INDEX(handle);
    const uint32_t generation = OBJECT_HANDLE_GENERATION(handle);

    /* Index 0 is never allocated; reject out-of-range indices. */
    if (index == 0 || index >= OBJECT_HANDLE_TABLE_CAPACITY)
        return NULL;

    object_handle_slot_t *slot = &table->slots[index];
    if (!slot->object || slot->generation != generation)
        return NULL;

    return slot;
}

void object_handle_table_init(object_handle_table_t *table)
{
    if (!table)
        return;

    memset(table, 0, sizeof(*table));
    for (uint32_t i = 0; i < OBJECT_HANDLE_TABLE_CAPACITY; i++)
        table->slots[i].generation = 1;
}

/*
 * Insert a handle in the lowest free slot >= @start, taking ownership of
 * ONE reference on success.  On failure the caller still owns its
 * reference.
 */
static int object_handle_table_insert_from(object_handle_table_t *table,
                                           object_header_t *object,
                                           uint32_t granted_access,
                                           uint32_t start,
                                           handle_t *out_handle)
{
    if (!table || !object || !out_handle)
        return OBJ_ERR_INVALID;
    if (start < 1)
        start = 1;

    for (uint32_t i = start; i < OBJECT_HANDLE_TABLE_CAPACITY; i++) {
        object_handle_slot_t *slot = &table->slots[i];

        if (slot->object)
            continue;

        slot->object = object;
        slot->granted_access = granted_access;
        __atomic_add_fetch(&object->handle_count, 1, __ATOMIC_RELAXED);
        table->count++;
        *out_handle = handle_encode(i, slot->generation);

        /* A type that counts handles by role (the pipe) sees the new one. */
        if (object->type && object->type->handle_add)
            object->type->handle_add(object, granted_access);
        return OBJ_OK;
    }

    return OBJ_ERR_NO_MEMORY;
}

static int object_handle_table_insert(object_handle_table_t *table,
                                      object_header_t *object,
                                      uint32_t granted_access,
                                      handle_t *out_handle)
{
    return object_handle_table_insert_from(table, object, granted_access, 1,
                                           out_handle);
}

/* Bump a generation, skipping 0 (0 would collide with the invalid handle). */
static void handle_generation_bump(object_handle_slot_t *slot)
{
    slot->generation = (slot->generation + 1) & 0xFFFFu;
    if (slot->generation == 0)
        slot->generation = 1;
}

object_header_t *object_from_handle(object_handle_table_t *table,
                                    handle_t handle, uint32_t access)
{
    object_handle_slot_t *slot = handle_resolve(table, handle);

    if (!slot)
        return NULL;
    if ((access & ~slot->granted_access) != 0)
        return NULL;

    return slot->object;
}

int object_handle_lookup(object_handle_table_t *table, handle_t handle,
                         object_header_t **out_object, uint32_t *out_granted)
{
    object_handle_slot_t *slot = handle_resolve(table, handle);

    if (!slot)
        return OBJ_ERR_HANDLE;

    if (out_object)
        *out_object = slot->object;
    if (out_granted)
        *out_granted = slot->granted_access;
    return OBJ_OK;
}

int object_handle_insert_granted(object_handle_table_t *table,
                                 object_header_t *object,
                                 uint32_t granted_access,
                                 handle_t *out_handle)
{
    /*
     * No access check by design: the capability already exists (the sender
     * held @object under @granted_access), so the insert only materializes
     * the same authority in another table.
     */
    return object_handle_table_insert(table, object, granted_access,
                                      out_handle);
}

int object_handle_restrict(object_handle_table_t *table, handle_t handle,
                           uint32_t mask, handle_t *out_handle)
{
    object_handle_slot_t *slot = handle_resolve(table, handle);
    object_header_t *object;
    uint32_t granted;
    int status;

    if (!slot || !out_handle)
        return OBJ_ERR_HANDLE;

    /*
     * A mask can only REMOVE rights: new_granted is a subset of the
     * handle's grant, and mask bits the handle never had are silently
     * ignored (granted & mask).  The original handle is untouched; the
     * caller gets an independent handle with the reduced grant.
     */
    object = slot->object;
    granted = slot->granted_access & mask;

    object_reference(object);
    status = object_handle_table_insert(table, object, granted, out_handle);
    if (status != OBJ_OK)
        object_dereference(object);

    return status;
}

int object_close_detach(object_handle_table_t *table, handle_t handle,
                        object_header_t **out_object, uint32_t *out_granted)
{
    object_handle_slot_t *slot = handle_resolve(table, handle);

    if (!slot)
        return OBJ_ERR_HANDLE;

    object_header_t *object = slot->object;
    const uint32_t granted = slot->granted_access;

    /* Clear the slot BEFORE dropping the reference: a double close can
     * never dereference the same handle-held reference twice. */
    slot->object = NULL;
    slot->granted_access = 0;
    handle_generation_bump(slot);
    table->count--;

    if (__atomic_fetch_sub(&object->handle_count, 1, __ATOMIC_RELAXED) == 0)
        panic("object: handle_count underflow");

    if (out_object)
        *out_object = object;
    if (out_granted)
        *out_granted = granted;
    return OBJ_OK;
}

void object_close_finish(object_header_t *object, uint32_t granted)
{
    if (!object)
        return;

    /*
     * Notify the type while the object is still alive: dropping the last
     * reference below may run its destroy callback and free it.
     */
    if (object->type && object->type->handle_remove)
        object->type->handle_remove(object, granted);

    object_dereference(object);
}

int object_close(object_handle_table_t *table, handle_t handle)
{
    object_header_t *object = NULL;
    uint32_t granted = 0;
    int status = object_close_detach(table, handle, &object, &granted);

    if (status != OBJ_OK)
        return status;

    object_close_finish(object, granted);
    return OBJ_OK;
}

int object_handle_duplicate(object_handle_table_t *src_table,
                            handle_t src_handle,
                            object_handle_table_t *dst_table,
                            handle_t *dst_handle)
{
    object_handle_slot_t *src = handle_resolve(src_table, src_handle);

    if (!src)
        return OBJ_ERR_HANDLE;
    if (!dst_table || !dst_handle)
        return OBJ_ERR_INVALID;

    /*
     * Insert takes ownership of one reference on success.  On failure it
     * leaves the object untouched, so drop the reference we just added:
     * the source table and the refcount end up exactly as they were.
     */
    object_header_t *object = src->object;
    object_reference(object);

    int status = object_handle_table_insert(dst_table, object,
                                            src->granted_access, dst_handle);
    if (status != OBJ_OK)
        object_dereference(object);

    return status;
}

int object_handle_dup(object_handle_table_t *table, handle_t handle,
                      handle_t *out_handle)
{
    return object_handle_dup_from(table, handle, 1, out_handle);
}

int object_handle_dup_from(object_handle_table_t *table, handle_t handle,
                           uint32_t min_slot, handle_t *out_handle)
{
    object_handle_slot_t *src = handle_resolve(table, handle);
    object_header_t *object;
    int status;

    if (!src || !out_handle)
        return OBJ_ERR_HANDLE;

    object = src->object;
    object_reference(object);

    status = object_handle_table_insert_from(table, object,
                                             src->granted_access, min_slot,
                                             out_handle);
    if (status != OBJ_OK)
        object_dereference(object);

    return status;
}

int object_handle_dup_to(object_handle_table_t *table, handle_t handle,
                         handle_t target, handle_t *out_handle)
{
    object_handle_slot_t *src = handle_resolve(table, handle);
    const uint32_t index = OBJECT_HANDLE_INDEX(target);
    object_handle_slot_t *slot;
    object_header_t *object;
    int status;

    if (!src || !out_handle)
        return OBJ_ERR_HANDLE;
    if (index == 0 || index >= OBJECT_HANDLE_TABLE_CAPACITY)
        return OBJ_ERR_HANDLE;

    /* Same slot: this is dup2(fd, fd), a no-op returning the fd. */
    if (index == OBJECT_HANDLE_INDEX(handle)) {
        *out_handle = handle;
        return OBJ_OK;
    }

    /*
     * Replace, dup2-style: close whatever occupies the destination first.
     * That bumps its generation and runs the type's handle_remove hook, so
     * a pipe end installed there is accounted for exactly once.
     */
    slot = &table->slots[index];
    if (slot->object) {
        status = object_close(table,
                              handle_encode(index, slot->generation));
        if (status != OBJ_OK)
            return status;
    }

    object = src->object;
    object_reference(object);

    slot = &table->slots[index];
    slot->object = object;
    slot->granted_access = src->granted_access;
    __atomic_add_fetch(&object->handle_count, 1, __ATOMIC_RELAXED);
    table->count++;
    *out_handle = handle_encode(index, slot->generation);

    if (object->type && object->type->handle_add)
        object->type->handle_add(object, slot->granted_access);
    return OBJ_OK;
}

int object_handle_table_duplicate(object_handle_table_t *src,
                                  object_handle_table_t *dst)
{
    if (!src || !dst)
        return OBJ_ERR_INVALID;

    for (uint32_t i = 1; i < OBJECT_HANDLE_TABLE_CAPACITY; i++) {
        object_handle_slot_t *slot = &src->slots[i];
        object_handle_slot_t *target = &dst->slots[i];

        if (!slot->object)
            continue;

        /*
         * Keep the descriptor VALUE identical in the child: a handle
         * embeds its slot generation, and fork inherits the parent's fd
         * numbers (POSIX).  Inserting into the first free slot instead
         * would hand out a different generation and make every inherited
         * fd stale in the child.
         */
        if (target->object)
            return OBJ_ERR_INVALID; /* dst is expected to be empty */

        object_reference(slot->object);
        target->object = slot->object;
        target->granted_access = slot->granted_access;
        target->generation = slot->generation;
        __atomic_add_fetch(&slot->object->handle_count, 1, __ATOMIC_RELAXED);
        dst->count++;

        /* The child's handles are new handles on the same objects. */
        if (slot->object->type && slot->object->type->handle_add)
            slot->object->type->handle_add(slot->object,
                                           slot->granted_access);
    }

    return OBJ_OK;
}

void object_handle_table_destroy(object_handle_table_t *table)
{
    if (!table)
        return;

    for (uint32_t i = 1; i < OBJECT_HANDLE_TABLE_CAPACITY; i++) {
        object_handle_slot_t *slot = &table->slots[i];

        if (!slot->object)
            continue;

        object_header_t *object = slot->object;
        const uint32_t granted = slot->granted_access;
        slot->object = NULL;
        slot->granted_access = 0;
        handle_generation_bump(slot);

        if (__atomic_fetch_sub(&object->handle_count, 1, __ATOMIC_RELAXED) == 0)
            panic("object: handle_count underflow");

        /* Same as object_close: notify before the last reference drops. */
        if (object->type && object->type->handle_remove)
            object->type->handle_remove(object, granted);

        object_dereference(object);
    }

    memset(table, 0, sizeof(*table));
}

/* ------------------------------------------------------------------ */
/* Open                                                                */
/* ------------------------------------------------------------------ */

/* Number of non-empty components; bounds parse recursion up front. */
static int object_path_depth(const char *path)
{
    int depth = 0;

    while (*path) {
        while (*path == '/')
            path++;
        if (!*path)
            break;
        depth++;
        while (*path && *path != '/')
            path++;
    }

    return depth;
}

/*
 * Map a requested OBJECT_ACCESS_* mask onto the Unix R/W/X vocabulary the
 * DAC check understands.  Delegation (TRANSFER) is not an object-access
 * right of its own: a handle may always be forwarded with the rights it
 * already holds, so it adds no requirement here.  DELETE names a
 * namespace operation on the parent directory, not a right on the object.
 */
static unsigned object_access_want(uint32_t access)
{
    unsigned want = 0;

    if (access & (OBJECT_ACCESS_READ | OBJECT_ACCESS_IPC_RECV))
        want |= R_READ;
    if (access & (OBJECT_ACCESS_WRITE | OBJECT_ACCESS_IPC_SEND |
                  OBJECT_ACCESS_IPC_CALL))
        want |= R_WRITE;
    if (access & OBJECT_ACCESS_EXECUTE)
        want |= R_EXEC;
    return want;
}

int object_insert_handle(object_header_t *object, uint32_t access,
                         const cred_t *cred, object_handle_table_t *table,
                         handle_t *out_handle, uint32_t *out_granted)
{
    if (!object || !table || !out_handle || !cred)
        return OBJ_ERR_INVALID;

    /*
     * Reject zero-access opens: otherwise a caller passing access == 0
     * could open a mode == 0 object because (0 & ~0) == 0.  Grant only the
     * requested subset (least privilege) rather than inflating the handle.
     */
    if (access == 0)
        return OBJ_ERR_ACCESS;

    const unsigned want = object_access_want(access);
    int rc = security_check(cred, &object->security, want, 0u, 1);
    /*
     * CAP_IPC_OWNER overrides endpoint DAC (Auth-A §3.5).  The IPC access
     * bits only have a meaning on IPC objects (endpoints), so the override
     * is effectively scoped to them even though the check is generic.
     */
    if (rc < 0 &&
        (access & (OBJECT_ACCESS_IPC_CALL | OBJECT_ACCESS_IPC_SEND |
                   OBJECT_ACCESS_IPC_RECV)) != 0 &&
        cred_has_cap(cred, CAP_IPC_OWNER))
        rc = 0;
    if (rc < 0)
    {
        klog_audit(LOG_EVENT_AUTH_DENIED, rc, "object",
                   "open denied access=0x%x euid=%u mode=0x%x",
                   access, (unsigned)cred->euid,
                   (unsigned)object->security.mode);
        return OBJ_ERR_ACCESS;
    }

    const uint32_t effective = access;
    handle_t handle;
    int status = object_handle_table_insert(table, object, effective, &handle);
    if (status != OBJ_OK)
        return status;

    *out_handle = handle;
    if (out_granted)
        *out_granted = effective;
    return OBJ_OK;
}

int object_open(object_header_t *root, const char *path, uint32_t access,
                const cred_t *cred, object_handle_table_t *table,
                handle_t *out_handle, uint32_t *out_granted)
{
    if (!root || !path || !table || !out_handle || !cred)
        return OBJ_ERR_INVALID;
    if (object_path_depth(path) > OBJECT_MAX_PATH_DEPTH)
        return OBJ_ERR_TOO_DEEP;

    object_header_t *object = NULL;
    int status = object_lookup(root, path, access, cred, &object);
    if (status != OBJ_OK)
        return status;

    status = object_insert_handle(object, access, cred, table,
                                  out_handle, out_granted);
    if (status != OBJ_OK) {
        /* The table is unchanged; give back the lookup reference. */
        object_dereference(object);
        return status;
    }

    return OBJ_OK;
}

/* ------------------------------------------------------------------ */
/* Init                                                                */
/* ------------------------------------------------------------------ */

int object_init(void)
{
    if (object_manager_initialized)
        return OBJ_OK;

    object_header_t *root = object_create(&directory_object_type,
                                          sizeof(object_directory_t),
                                          NULL);
    if (!root)
        return OBJ_ERR_NO_MEMORY;

    /* Kept alive forever by this global reference. */
    root_object = root;
    object_manager_initialized = 1;
    return OBJ_OK;
}

object_header_t *object_root(void)
{
    return root_object;
}

object_header_t *object_directory_create(const object_security_t *security)
{
    return object_create(&directory_object_type, sizeof(object_directory_t),
                         security);
}

object_type_t *object_directory_type(void)
{
    return &directory_object_type;
}
