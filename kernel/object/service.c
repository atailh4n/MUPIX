// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/service.h>

#include <kernel/errno.h>
#include <kernel/errno_map.h>
#include <kernel/fd.h>
#include <kernel/object.h>
#include <kernel/task.h>

#include <arch/spinlock.h>
#include <string.h>

/*
 * Service namespace: /services/<name> -> object.
 *
 * LOCKING
 *   service_lock serializes the publish/unpublish check-then-act (a name
 *   must not be claimed twice) and is never held across a block.  The
 *   object manager's own namespace lock protects the directory entry lists;
 *   the order is
 *
 *       service_lock -> object namespace lock
 *
 *   object_find() and object_insert() take the namespace lock internally
 *   and release it before returning, so no code path takes them in the
 *   other order.  service_open() takes no service_lock: the lookup is
 *   protected by the object manager alone.
 *
 * ACCESS
 *   /services is root-owned with mode 0, like the per-device objects.  The
 *   directory walk does not enforce directory modes yet (same as
 *   /devices), so the final object's security is what decides an open:
 *   endpoints are owned by the server's uid with mode ALL.  Publish and
 *   unpublish are additionally gated on uid 0 here.
 */

static object_header_t *service_directory;
static spinlock_t service_lock = SPINLOCK_INIT;

/* Validate a kernel-copied name: non-empty, no '/', at most 63 bytes. */
static int service_name_check(const char *name)
{
    size_t len = 0;

    if (!name || name[0] == '\0')
        return -EINVAL;

    while (name[len]) {
        if (name[len] == '/')
            return -EINVAL;
        len++;
    }
    if (len > SERVICE_NAME_MAX)
        return -ENAMETOOLONG;
    return 0;
}

/* Root-only gate for the namespace mutations (a capability model is future
 * work, like per-service modes). */
static int service_root_only(void)
{
    task_t *task = task_get_current();

    if (!task || !task->proc)
        return -ESRCH;
    return task->proc->uid == 0 ? 0 : -EACCES;
}

int service_init(void)
{
    object_security_t security;

    if (service_directory)
        return 0;

    security.owner_id = 0;
    security.mode = 0;

    object_header_t *dir = object_directory_create(&security);
    if (!dir)
        return -ENOMEM;

    const int rc = object_insert(dir, object_root(),
                                 SERVICE_DIRECTORY_NAME);
    if (rc != OBJ_OK) {
        object_dereference(dir);
        return errno_from_object(rc);
    }

    /* The name is weak; this reference is what keeps the directory alive. */
    service_directory = dir;
    return 0;
}

int service_publish(int fd, const char *name)
{
    int rc = service_name_check(name);
    uint32_t flags;

    if (rc < 0)
        return rc;
    if (!service_directory)
        return -ENODEV;

    rc = service_root_only();
    if (rc < 0)
        return rc;

    object_header_t *object = fd_get_object(fd, 0);
    if (!object)
        return -EBADF;

    /*
     * Pin the object: threads of one process share the descriptor table, so
     * another thread could close @fd (and drop the last reference) while we
     * are naming it.  The name itself stays weak.
     */
    object_reference(object);

    spin_lock_irqsave(&service_lock, &flags);

    object_header_t *existing = object_find(service_directory, name);
    if (existing) {
        /* Same object under the same name is idempotent; anything else is a
         * conflict.  Drop the references after the unlock (they can be the
         * object's last ones). */
        rc = (existing == object) ? 0 : -EEXIST;
        spin_unlock_irqrestore(&service_lock, flags);
        object_dereference(existing);
        object_dereference(object);
        return rc;
    }

    rc = object_insert(object, service_directory, name);
    spin_unlock_irqrestore(&service_lock, flags);
    object_dereference(object);
    return errno_from_object(rc);
}

int service_unpublish(const char *name)
{
    int rc = service_name_check(name);
    uint32_t flags;

    if (rc < 0)
        return rc;
    if (!service_directory)
        return -ENODEV;

    rc = service_root_only();
    if (rc < 0)
        return rc;

    spin_lock_irqsave(&service_lock, &flags);

    object_header_t *object = object_find(service_directory, name);
    if (!object) {
        spin_unlock_irqrestore(&service_lock, flags);
        return -ENOENT;
    }

    /* The reference taken by object_find keeps the name (and the object)
     * stable until we drop it below. */
    rc = object_remove(object);
    spin_unlock_irqrestore(&service_lock, flags);
    object_dereference(object);
    return errno_from_object(rc);
}

int service_open(const char *name, uint32_t access)
{
    task_t *task = task_get_current();
    handle_t handle;
    uint32_t granted;
    int rc;
    int fd;

    rc = service_name_check(name);
    if (rc < 0)
        return rc;
    if (!service_directory)
        return -ENODEV;
    if (!task || !task->proc || !task->proc->objects)
        return -EBADF;

    rc = object_open(service_directory, name, access, task->proc->uid,
                     task->proc->objects, &handle, &granted);
    if (rc != OBJ_OK)
        return errno_from_object(rc);
    (void)granted;

    fd = fd_install_handle(handle);
    if (fd < 0) {
        object_close(task->proc->objects, handle);
        return fd;
    }
    return fd;
}
