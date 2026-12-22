// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/* Run init's real registry policy in the IPC / hotplug harness. The harness
 * has no PID 1 event loop, so serialize requests and model its descriptors
 * with references to real kernel endpoints. Guest tests cover the wire. */
#include "user/init/registry.h"

static pthread_mutex_t registry_mutex = PTHREAD_MUTEX_INITIALIZER;
static object_header_t *registry_caps[FD_MAX];

static int host_endpoint_status(int slot)
{
    return ipc_endpoint_status(registry_caps[slot]);
}

static void host_release(int slot)
{
    object_dereference(registry_caps[slot]);
    registry_caps[slot] = NULL;
}

static registry_t host_registry = {
    .status = host_endpoint_status,
    .release = host_release,
};

static void host_registry_sweep(void)
{
    pthread_mutex_lock(&registry_mutex);
    registry_sweep(&host_registry);
    pthread_mutex_unlock(&registry_mutex);
}

static int host_publish(int fd, const char *name, uint32_t *generation)
{
    task_t *task = task_get_current();
    object_header_t *cap;
    uint32_t rights;
    int rc = fd_resolve_for_transfer(task, fd, OBJECT_ACCESS_IPC_CALL |
                                     OBJECT_ACCESS_TRANSFER, &cap, &rights);
    if (rc < 0)
        return rc;
    pthread_mutex_lock(&registry_mutex);
    registry_sweep(&host_registry);
    int slot = 0;
    while (slot < FD_MAX && registry_caps[slot])
        slot++;
    rc = -EMFILE;
    if (slot < FD_MAX)
    {
        uint32_t ignored;
        registry_caps[slot] = cap;
        rc = registry_publish(&host_registry, name, slot, OBJECT_ACCESS_IPC_CALL,
                              1, task->proc->pid, 1, generation ? generation : &ignored);
        if (rc < 0)
            registry_caps[slot] = NULL;
    }
    pthread_mutex_unlock(&registry_mutex);
    if (rc < 0)
        object_dereference(cap);
    return rc;
}

static int host_open(const char *name, unsigned rights)
{
    uint32_t gen;
    pthread_mutex_lock(&registry_mutex);
    int rc = registry_lookup(&host_registry, name, rights, 1, &gen);
    if (rc >= 0)
    {
        object_header_t *obj = registry_caps[rc];
        object_reference(obj);
        rc = fd_install_object(obj, rights);
        if (rc < 0)
            object_dereference(obj);
    }
    pthread_mutex_unlock(&registry_mutex);
    return rc;
}
