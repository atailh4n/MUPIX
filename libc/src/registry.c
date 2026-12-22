// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <errno.h>
#include <ipc.h>
#include <registry_ipc.h>
#include <string.h>
#include <unistd.h>

/* Set by libc startup, or explicitly by an init before exec. */
static int registry_fd = -1;

void service_set_registry(int fd)
{
    registry_fd = fd;
}

int service_registry_fd(void)
{
    return registry_fd;
}

static int fail(int err)
{
    errno = err;
    return -1;
}

static int request(unsigned op, const char *name, unsigned rights, unsigned version,
                   int fd, uint32_t generation, uint32_t *out_generation)
{
    if (!name || !*name)
        return fail(EINVAL);
    size_t len = 0;
    while (name[len])
    {
        if (len == REGISTRY_NAME_BYTES)
            return fail(ENAMETOOLONG);
        if (name[len++] == '/')
            return fail(EINVAL);
    }
    if (registry_fd < 0)
        return fail(ENOENT);
    if (rights > 255)
        return fail(EACCES);
    if (version > 65535 || (op != REGISTRY_REMOVE && !version))
        return fail(EINVAL);

    mupix_ipc_msg_t m;
    ipc_msg_init(&m, REGISTRY_PROTO);
    m.deadline_ns = 2000000000ULL;
    m.words[0] = op | (rights << 8) | ((uint64_t)version << 16) |
                 ((uint64_t)generation << 32);
    memcpy(&m.words[1], name, len);
    if (op == REGISTRY_PUBLISH)
    {
        m.cap_fd = fd;
        m.cap_rights = ACCESS_IPC_CALL | ACCESS_TRANSFER;
    }
    if (ipc_call_v2(registry_fd, &m) < 0)
        return -1;
    if (m.proto != REGISTRY_PROTO || m.words[0] != 0 ||
        (m.cap_fd >= 0) != (op == REGISTRY_OPEN) ||
        (m.cap_fd >= 0 && m.cap_rights != rights))
    {
        if (m.cap_fd >= 0)
            close(m.cap_fd);
        return fail(m.proto == REGISTRY_PROTO && (int64_t)m.words[0] < 0 &&
                    (int64_t)m.words[0] >= -4095 ? -(int)m.words[0] : EIO);
    }
    if (out_generation)
        *out_generation = (uint32_t)m.words[1];
    return op == REGISTRY_OPEN ? m.cap_fd : 0;
}

int service_publish(int fd, const char *name, unsigned version, uint32_t *generation)
{
    if (fd < 0 || !generation)
        return fail(EINVAL);
    return request(REGISTRY_PUBLISH, name, 0, version, fd, 0, generation);
}

int service_unpublish(const char *name, uint32_t generation)
{
    return request(REGISTRY_REMOVE, name, 0, 0, -1, generation, 0);
}

int service_open_version(const char *name, unsigned rights, unsigned version,
                         uint32_t *generation)
{
    return request(REGISTRY_OPEN, name, rights, version, -1, 0, generation);
}

int service_open(const char *name, unsigned rights)
{
    return service_open_version(name, rights, 1, 0);
}
