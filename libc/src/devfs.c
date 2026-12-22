// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <devfs.h>

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern uintptr_t syscall(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c);
extern uintptr_t syscall5(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c,
                          uintptr_t d, uintptr_t e);

/*
 * /dev client and server helper (task 02 V7).
 *
 * The kernel provider sends one 4-word IPC call per operation with a
 * shared-memory window capability.  A server that published a node with
 * dev_register() receives those calls on the registered endpoint, hands
 * the window descriptor to devfs_server_handle() and replies with the
 * returned status.
 */

int dev_register(const char *name, int ep, uint32_t type,
                 const mupix_dev_sec_t *sec)
{
    return (int)syscall5(140, (uintptr_t)name, (uintptr_t)ep, (uintptr_t)type,
                         (uintptr_t)sec, 0);
}

int dev_unregister(const char *name)
{
    return (int)syscall(141, (uintptr_t)name, 0, 0);
}

/* Reserve a free address window and map the transferred shm page there. */
static void *devfs_map_window(int window_fd)
{
    void *hint = mmap(0, DEVFS_WINDOW_SIZE, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (hint == MAP_FAILED)
        return 0;
    if (munmap(hint, DEVFS_WINDOW_SIZE) < 0)
        return 0;
    if (shm_map(window_fd, hint, SHM_WRITABLE) < 0)
        return 0;
    return hint;
}

int devfs_server_handle(int window_fd, const devfs_server_ops_t *ops,
                        void *ctx)
{
    uint8_t payload[DEVFS_REQ_DATA_MAX];
    uint8_t rep_buf[DEVFS_REP_DATA_MAX];
    devfs_req_t req;
    devfs_rep_t rep;
    uint8_t *win;
    uint32_t payload_len;
    uint32_t rep_len = 0;
    int rc = -EINVAL;

    if (window_fd < 0 || !ops)
        return -EINVAL;

    win = devfs_map_window(window_fd);
    if (!win)
        return -EINVAL;

    memset(&rep, 0, sizeof(rep));
    rep.magic = DEVFS_REP_MAGIC;

    memcpy(&req, win, sizeof(req));
    if (req.magic != DEVFS_MAGIC || req.version != DEVFS_VERSION ||
        req.data_len > DEVFS_REQ_DATA_MAX)
    {
        rep.status = -EINVAL;
        goto out;
    }

    payload_len = req.data_len;
    if (payload_len)
        memcpy(payload, win + sizeof(req), payload_len);

    switch (req.op)
    {
    case DEVFS_OP_OPEN:
    {
        uint32_t token = 0;

        rc = ops->open ? ops->open(ctx, &req, &token) : -ENOTSUP;
        if (rc == 0)
            rep.token = token;
        break;
    }
    case DEVFS_OP_READ:
    {
        uint32_t done = 0;

        rc = ops->read ? ops->read(ctx, req.token, req.offset, rep_buf,
                                  req.data_cap, &done)
                       : -ENOTSUP;
        if (rc == 0)
            rep_len = done;
        break;
    }
    case DEVFS_OP_WRITE:
    {
        uint32_t done = 0;

        rc = ops->write ? ops->write(ctx, req.token, req.offset, payload,
                                    payload_len, &done)
                        : -ENOTSUP;
        if (rc == 0)
            rep_len = done;
        break;
    }
    case DEVFS_OP_CTL:
    {
        uint32_t out_len = 0;

        if (payload_len)
            memcpy(rep_buf, payload, payload_len);
        rc = ops->ctl ? ops->ctl(ctx, req.token, req.cmd, rep_buf, payload_len,
                                &out_len)
                      : -ENOTSUP;
        if (rc == 0)
            rep_len = out_len;
        break;
    }
    case DEVFS_OP_POLL:
    {
        uint16_t revents = 0;

        rc = ops->poll ? ops->poll(ctx, req.token, (uint16_t)req.flags,
                                  &revents)
                       : -ENOTSUP;
        if (rc == 0)
            rep.flags = revents;
        break;
    }
    case DEVFS_OP_CLOSE:
        rc = ops->close ? ops->close(ctx, req.token) : 0;
        break;
    default:
        rc = -EINVAL;
        break;
    }

    rep.status = rc;
    if (rep_len > DEVFS_REP_DATA_MAX)
    {
        rep_len = 0;
        rep.status = -EIO;
    }
    rep.data_len = rep_len;

out:
    memcpy(win, &rep, sizeof(rep));
    if (rep.data_len)
        memcpy(win + sizeof(rep), rep_buf, rep.data_len);
    (void)shm_unmap(win);
    return rep.status;
}
