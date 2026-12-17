// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libc/src/fsclient.c
#include <fsclient.h>

#include <errno.h>
#include <stddef.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/*
 * Client library for the filesystem server (fs_ipc.h).
 *
 * Every operation fills the one shared page, sends its handle as the
 * request capability and waits for the reply.  The server is a
 * rendezvous, so send() returning means the server took the request; the
 * reply then arrives on the same endpoint.
 */

/* Reserve a free page, then map the object there (shm_map needs unmapped
 * pages outside every VMA; the object is exactly one page). */
static void *map_page(int fd)
{
    void *hint = mmap(0, FS_IPC_BUF_SIZE, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (hint == MAP_FAILED)
        return 0;
    if (munmap(hint, FS_IPC_BUF_SIZE) < 0)
        return 0;
    if (shm_map(fd, hint, SHM_WRITABLE) < 0)
        return 0;
    return hint;
}

int fs_client_init(fs_client_t *client, int ep)
{
    if (!client || ep < 0)
    {
        errno = EINVAL;
        return -1;
    }

    memset(client, 0, sizeof(*client));
    client->ep = ep;
    client->buf_fd = -1;

    client->buf_fd = shm_create(FS_IPC_BUF_SIZE);
    if (client->buf_fd < 0)
        return -1;

    client->page = map_page(client->buf_fd);
    if (!client->page)
    {
        close(client->buf_fd);
        client->buf_fd = -1;
        return -1;
    }

    return 0;
}

void fs_client_destroy(fs_client_t *client)
{
    if (!client)
        return;

    if (client->page)
    {
        shm_unmap(client->page);
        client->page = 0;
    }
    if (client->buf_fd >= 0)
    {
        close(client->buf_fd);
        client->buf_fd = -1;
    }
}

/* One request/reply exchange carrying @cap (-1 for none).  Returns the
 * reply's value0, or -1 with errno set from the reply status. */
static int fs_exchange_cap(fs_client_t *client, uintptr_t op, uintptr_t arg0,
                           uintptr_t arg1, uintptr_t arg2, int cap)
{
    uintptr_t rep[4];
    int reply_cap = -1;
    intptr_t status;

    if (!client || client->ep < 0)
    {
        errno = EINVAL;
        return -1;
    }

    rep[0] = rep[1] = rep[2] = rep[3] = 0;
    if (send(client->ep, op, arg0, arg1, arg2, cap) < 0)
        return -1;
    if (recv(client->ep, rep, &reply_cap) < 0)
        return -1;
    if (reply_cap >= 0)
        close(reply_cap);

    status = (intptr_t)rep[FS_REP_STATUS];
    if (status < 0)
    {
        errno = (int)-status;
        return -1;
    }

    return (int)rep[FS_REP_VALUE0];
}

/* The common case: the shared page travels with the request. */
static int fs_exchange(fs_client_t *client, uintptr_t op, uintptr_t arg0,
                       uintptr_t arg1, uintptr_t arg2)
{
    return fs_exchange_cap(client, op, arg0, arg1, arg2, client->buf_fd);
}

/* Copy @path into the shared page; returns its length including the NUL,
 * or -1 (with errno) when it cannot fit. */
static int put_path(fs_client_t *client, const char *path)
{
    size_t len;

    if (!client || !client->page || !path)
    {
        errno = EINVAL;
        return -1;
    }

    len = strlen(path) + 1;
    if (len > FS_PATH_MAX || len > FS_IPC_BUF_SIZE)
    {
        errno = ENAMETOOLONG;
        return -1;
    }

    memcpy(client->page, path, len);
    return (int)len;
}

int fs_client_open(fs_client_t *client, const char *path, int flags)
{
    int len;

    if (!client || !client->page)
    {
        errno = EINVAL;
        return -1;
    }
    len = put_path(client, path);
    if (len < 0)
        return -1;

    return fs_exchange(client, FS_OP_OPEN, (uintptr_t)len, (uintptr_t)flags,
                       0);
}

int fs_client_read(fs_client_t *client, int fd, void *buf, uint32_t len)
{
    uint32_t done = 0;

    if (!client || !buf)
    {
        errno = EINVAL;
        return -1;
    }

    while (done < len)
    {
        uint32_t chunk = len - done;
        int got;

        if (chunk > FS_IPC_BUF_SIZE)
            chunk = FS_IPC_BUF_SIZE;

        got = fs_exchange(client, FS_OP_READ, (uintptr_t)fd,
                          (uintptr_t)chunk, 0);
        if (got < 0)
            return done > 0 ? (int)done : -1;
        if (got > 0)
            memcpy((uint8_t *)buf + done, client->page, (size_t)got);

        done += (uint32_t)got;
        if ((uint32_t)got < chunk)
            break; /* end of file */
    }

    return (int)done;
}

int fs_client_write(fs_client_t *client, int fd, const void *buf,
                    uint32_t len)
{
    uint32_t done = 0;

    if (!client || (!buf && len > 0))
    {
        errno = EINVAL;
        return -1;
    }

    while (done < len)
    {
        uint32_t chunk = len - done;
        int wrote;

        if (chunk > FS_IPC_BUF_SIZE)
            chunk = FS_IPC_BUF_SIZE;
        memcpy(client->page, (const uint8_t *)buf + done, chunk);

        wrote = fs_exchange(client, FS_OP_WRITE, (uintptr_t)fd,
                            (uintptr_t)chunk, 0);
        if (wrote < 0)
            return done > 0 ? (int)done : -1;

        done += (uint32_t)wrote;
        if ((uint32_t)wrote < chunk)
            break;
    }

    return (int)done;
}

int fs_client_close(fs_client_t *client, int fd)
{
    return fs_exchange_cap(client, FS_OP_CLOSE, (uintptr_t)fd, 0, 0, -1);
}

int fs_client_readdir(fs_client_t *client, int fd, fs_dirent_t *out)
{
    int rc;

    if (!client || !out)
    {
        errno = EINVAL;
        return -1;
    }

    rc = fs_exchange(client, FS_OP_READDIR, (uintptr_t)fd, 0, 0);
    if (rc < 0)
        return -1;
    memcpy(out, client->page, sizeof(*out));
    return 0;
}

int fs_client_stat(fs_client_t *client, const char *path, fs_stat_t *out)
{
    int len;
    int rc;

    if (!client || !out)
    {
        errno = EINVAL;
        return -1;
    }
    len = put_path(client, path);
    if (len < 0)
        return -1;

    rc = fs_exchange(client, FS_OP_STAT, (uintptr_t)len, 0, 0);
    if (rc < 0)
        return -1;
    memcpy(out, client->page, sizeof(*out));
    return 0;
}

int fs_client_create(fs_client_t *client, const char *path)
{
    int len = put_path(client, path);

    if (len < 0)
        return -1;
    return fs_exchange(client, FS_OP_CREATE, (uintptr_t)len, 0, 0) < 0 ? -1 : 0;
}

int fs_client_mkdir(fs_client_t *client, const char *path)
{
    int len = put_path(client, path);

    if (len < 0)
        return -1;
    return fs_exchange(client, FS_OP_MKDIR, (uintptr_t)len, 0, 0) < 0 ? -1 : 0;
}

int fs_client_unlink(fs_client_t *client, const char *path)
{
    int len = put_path(client, path);

    if (len < 0)
        return -1;
    return fs_exchange(client, FS_OP_UNLINK, (uintptr_t)len, 0, 0) < 0 ? -1 : 0;
}

int fs_client_lseek(fs_client_t *client, int fd, int offset, int whence)
{
    return fs_exchange_cap(client, FS_OP_LSEEK, (uintptr_t)fd,
                           (uintptr_t)(intptr_t)offset, (uintptr_t)whence, -1);
}

int fs_client_fstat(fs_client_t *client, int fd, fs_stat_t *out)
{
    int rc;

    if (!client || !out)
    {
        errno = EINVAL;
        return -1;
    }

    rc = fs_exchange(client, FS_OP_FSTAT, (uintptr_t)fd, 0, 0);
    if (rc < 0)
        return -1;
    memcpy(out, client->page, sizeof(*out));
    return 0;
}

int fs_client_truncate(fs_client_t *client, const char *path)
{
    int len = put_path(client, path);

    if (len < 0)
        return -1;
    return fs_exchange(client, FS_OP_TRUNCATE, (uintptr_t)len, 0, 0) < 0 ? -1
                                                                        : 0;
}

/* ------------------------------------------------------------------ */
/* Default client, discovered by name                                  */
/* ------------------------------------------------------------------ */

/*
 * The endpoint is opened once from /services/fs and kept for the process
 * lifetime: the server protocol is a rendezvous on one endpoint and there is
 * no per-request setup worth repeating.  The shared page is created by
 * fs_client_init().
 */
static fs_client_t default_client;
static int default_client_state; /* 0 = not tried, 1 = ready, -1 = failed */

static fs_client_t *default_client_get(void)
{
    if (default_client_state == 0)
    {
        const int ep = service_open("fs", ACCESS_READ | ACCESS_WRITE);

        if (ep < 0)
            default_client_state = -1;
        else if (fs_client_init(&default_client, ep) == 0)
            default_client_state = 1;
        else
        {
            close(ep);
            default_client_state = -1;
        }
    }
    return default_client_state == 1 ? &default_client : 0;
}

/* Is the filesystem service reachable?  Initialises the default client. */
int fs_available(void)
{
    return default_client_get() != 0;
}

int fs_open(const char *path, int flags)
{
    fs_client_t *client = default_client_get();

    return client ? fs_client_open(client, path, flags) : -1;
}

int fs_read(int fd, void *buf, uint32_t len)
{
    fs_client_t *client = default_client_get();

    return client ? fs_client_read(client, fd, buf, len) : -1;
}

int fs_write(int fd, const void *buf, uint32_t len)
{
    fs_client_t *client = default_client_get();

    return client ? fs_client_write(client, fd, buf, len) : -1;
}

int fs_close(int fd)
{
    fs_client_t *client = default_client_get();

    return client ? fs_client_close(client, fd) : -1;
}

int fs_readdir(int fd, fs_dirent_t *out)
{
    fs_client_t *client = default_client_get();

    return client ? fs_client_readdir(client, fd, out) : -1;
}

int fs_stat(const char *path, fs_stat_t *out)
{
    fs_client_t *client = default_client_get();

    return client ? fs_client_stat(client, path, out) : -1;
}

int fs_create(const char *path)
{
    fs_client_t *client = default_client_get();

    return client ? fs_client_create(client, path) : -1;
}

int fs_mkdir(const char *path)
{
    fs_client_t *client = default_client_get();

    return client ? fs_client_mkdir(client, path) : -1;
}

int fs_unlink(const char *path)
{
    fs_client_t *client = default_client_get();

    return client ? fs_client_unlink(client, path) : -1;
}

int fs_lseek(int fd, int offset, int whence)
{
    fs_client_t *client = default_client_get();

    return client ? fs_client_lseek(client, fd, offset, whence) : -1;
}

int fs_fstat(int fd, fs_stat_t *out)
{
    fs_client_t *client = default_client_get();

    return client ? fs_client_fstat(client, fd, out) : -1;
}

int fs_truncate(const char *path)
{
    fs_client_t *client = default_client_get();

    return client ? fs_client_truncate(client, path) : -1;
}
