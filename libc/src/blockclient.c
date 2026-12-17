// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libc/src/blockclient.c
#include <blockclient.h>

#include <block_ipc.h>
#include <device.h>
#include <errno.h>
#include <stddef.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/*
 * Client side of the block-server protocol.
 *
 * One exchange is send(ep, op, lba_hi, lba_lo, count, cap) followed by
 * recv(ep, reply).  The data buffer is a DMA buffer (virtio-blk needs its
 * physical address in the server), mapped once and reused; only its
 * handle travels with each request.
 */

/* Reserve a free window, then map the object there (shm_map needs pages
 * that are unmapped and outside every VMA; there is no size query). */
static void *map_object(int fd, size_t size)
{
    void *hint = mmap(0, size, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (hint == MAP_FAILED)
        return 0;
    if (munmap(hint, size) < 0)
        return 0;
    if (shm_map(fd, hint, SHM_WRITABLE) < 0)
        return 0;
    return hint;
}

/* One request/reply exchange.  @cap is the buffer handle or -1. */
static int block_exchange(block_client_t *client, uintptr_t op, uint64_t lba,
                          uint32_t count, int cap, uintptr_t rep[4])
{
    int reply_cap = -1;

    rep[0] = rep[1] = rep[2] = rep[3] = 0;
    if (send(client->ep, op, (uintptr_t)(lba >> 32),
             (uintptr_t)(uint32_t)lba, (uintptr_t)count, cap) < 0)
        return -1;
    if (recv(client->ep, rep, &reply_cap) < 0)
        return -1;
    if (reply_cap >= 0)
        close(reply_cap);
    return 0;
}

/*
 * Discover the block server by name.  The descriptor stays open for the
 * client's lifetime (the server protocol is a rendezvous on one endpoint);
 * block_client_close() releases it.
 */
int block_client_init_service(block_client_t *client)
{
    int ep = service_open("block", ACCESS_READ | ACCESS_WRITE);

    if (ep < 0)
        return -1;
    if (block_client_init(client, ep) < 0)
    {
        close(ep);
        return -1;
    }
    client->owns_ep = 1;
    return 0;
}

int block_client_init(block_client_t *client, int ep)
{
    uintptr_t rep[4];
    intptr_t status;

    if (!client)
    {
        errno = EINVAL;
        return -1;
    }

    memset(client, 0, sizeof(*client));
    client->ep = ep;
    client->owns_ep = 0;
    client->buf_fd = -1;
    client->buf_size = BLOCK_IPC_MAX_BYTES;

    client->buf_fd = dma_create(client->buf_size);
    if (client->buf_fd < 0)
        return -1;

    client->buf = map_object(client->buf_fd, client->buf_size);
    if (!client->buf)
    {
        close(client->buf_fd);
        client->buf_fd = -1;
        return -1;
    }

    if (block_exchange(client, BLOCK_OP_QUERY, 0, 0, -1, rep) < 0)
    {
        block_client_close(client);
        return -1;
    }

    status = (intptr_t)rep[BLOCK_REP_STATUS];
    if (status < 0)
    {
        block_client_close(client);
        errno = (int)-status;
        return -1;
    }

    client->sector_size = (uint32_t)rep[BLOCK_REP_BYTES];
    client->sector_count = (uint64_t)(uint32_t)rep[BLOCK_REP_VALUE0] |
                           ((uint64_t)(uint32_t)rep[BLOCK_REP_VALUE1] << 32);

    if (client->sector_size == 0 ||
        client->sector_size > client->buf_size ||
        client->sector_count == 0)
    {
        block_client_close(client);
        errno = ENODEV;
        return -1;
    }

    return 0;
}

static int block_transfer(block_client_t *client, uint64_t lba, uint32_t count,
                          void *data, int is_write)
{
    uint32_t max_sectors;
    uint8_t *p = data;

    if (!client || !client->buf || !data || client->sector_size == 0)
    {
        errno = EINVAL;
        return -1;
    }

    max_sectors = client->buf_size / client->sector_size;

    while (count > 0)
    {
        const uint32_t chunk = count > max_sectors ? max_sectors : count;
        const uint32_t bytes = chunk * client->sector_size;
        uintptr_t rep[4];
        intptr_t status;

        if (is_write)
            memcpy(client->buf, p, bytes);

        if (block_exchange(client, is_write ? BLOCK_OP_WRITE : BLOCK_OP_READ,
                           lba, chunk, client->buf_fd, rep) < 0)
            return -1;

        status = (intptr_t)rep[BLOCK_REP_STATUS];
        if (status < 0)
        {
            errno = (int)-status;
            return -1;
        }
        if (rep[BLOCK_REP_BYTES] != (uintptr_t)bytes)
        {
            errno = EIO;
            return -1;
        }

        if (!is_write)
            memcpy(p, client->buf, bytes);

        p += bytes;
        lba += chunk;
        count -= chunk;
    }

    return 0;
}

int block_client_read(block_client_t *client, uint64_t lba, uint32_t count,
                      void *dst)
{
    return block_transfer(client, lba, count, dst, 0);
}

int block_client_write(block_client_t *client, uint64_t lba, uint32_t count,
                       const void *src)
{
    return block_transfer(client, lba, count, (void *)src, 1);
}

void block_client_close(block_client_t *client)
{
    if (!client)
        return;

    if (client->buf)
    {
        shm_unmap(client->buf);
        client->buf = 0;
    }
    if (client->buf_fd >= 0)
    {
        close(client->buf_fd);
        client->buf_fd = -1;
    }
    if (client->owns_ep && client->ep >= 0)
    {
        close(client->ep);
        client->ep = -1;
        client->owns_ep = 0;
    }
}
