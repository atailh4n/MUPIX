// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libc/src/blockclient.c
#include <blockclient.h>

#include <block_ipc.h>
#include <device.h>
#include <errno.h>
#include <ipc.h>
#include <stddef.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define BLOCK_V2_TIMEOUT_NS (5000ULL * 1000000ULL)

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

static int init_v2_common(block_client_t *client, int ep, int owns_ep)
{
    mupix_ipc_msg_t m;

    if (!client || ep < 0)
    {
        errno = EINVAL;
        return -1;
    }

    memset(client, 0, sizeof(*client));
    client->ep = ep;
    client->owns_ep = owns_ep;
    client->is_v2 = 1;
    client->buf_fd = -1;
    client->buf_size = BLOCK_IPC_MAX_BYTES;

    /* Prefer zero-copy DMA buffer if root; fall back to plain SHM otherwise. */
    client->buf_fd = dma_create(client->buf_size);
    if (client->buf_fd < 0)
        client->buf_fd = shm_create(client->buf_size);
    if (client->buf_fd < 0)
    {
        block_client_close(client);
        return -1;
    }

    client->buf = map_object(client->buf_fd, client->buf_size);
    if (!client->buf)
    {
        block_client_close(client);
        return -1;
    }

    ipc_msg_init(&m, BLOCK_V2_IPC_PROTO);
    m.words[0] = block_v2_pack_req0(BLOCK_V2_OP_QUERY, 0u);
    m.deadline_ns = BLOCK_V2_TIMEOUT_NS;

    if (ipc_call_v2(client->ep, &m) < 0)
    {
        const int err = errno;
        block_client_close(client);
        errno = err;
        return -1;
    }

    const int status = (int)(int64_t)m.words[0];
    if (status < 0)
    {
        block_client_close(client);
        errno = -status;
        return -1;
    }

    client->sector_size = (uint32_t)(m.words[1] & 0xFFFFFFFFu);
    client->flags = (uint32_t)(m.words[1] >> 32);
    client->sector_count = m.words[2];
    client->dev_id = block_v2_id_dev_id(m.words[3]);
    client->dev_gen = block_v2_id_dev_gen(m.words[3]);
    client->owner_gen = block_v2_id_owner_gen(m.words[3]);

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

int block_client_init_service(block_client_t *client)
{
    return block_client_init_v2(client, "block");
}

int block_client_init_v2(block_client_t *client, const char *service_name)
{
    if (!client || !service_name || !service_name[0])
    {
        errno = EINVAL;
        return -1;
    }

    int ep = service_open(service_name, ACCESS_IPC_CALL);
    if (ep < 0)
        return -1;

    return init_v2_common(client, ep, 1);
}

int block_client_init(block_client_t *client, int ep)
{
    return init_v2_common(client, ep, 0);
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
        mupix_ipc_msg_t m;

        if (is_write)
            memcpy(client->buf, p, bytes);

        ipc_msg_init(&m, BLOCK_V2_IPC_PROTO);
        m.words[0] = block_v2_pack_req0(
            is_write ? BLOCK_V2_OP_WRITE : BLOCK_V2_OP_READ, chunk);
        m.words[1] = lba;
        m.words[2] = 0;
        m.words[3] = (uint64_t)client->owner_gen;
        m.cap_fd = client->buf_fd;
        m.cap_rights = is_write ? ACCESS_READ
                                : (ACCESS_READ | ACCESS_WRITE);
        m.deadline_ns = BLOCK_V2_TIMEOUT_NS;

        if (ipc_call_v2(client->ep, &m) < 0)
            return -1;

        const int st = (int)(int64_t)m.words[0];
        if (st < 0)
        {
            errno = -st;
            return -1;
        }
        if (m.words[1] != (uint64_t)bytes)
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

int block_client_flush(block_client_t *client)
{
    mupix_ipc_msg_t m;

    if (!client)
    {
        errno = EINVAL;
        return -1;
    }

    ipc_msg_init(&m, BLOCK_V2_IPC_PROTO);
    m.words[0] = block_v2_pack_req0(BLOCK_V2_OP_FLUSH, 0u);
    m.words[3] = (uint64_t)client->owner_gen;
    m.deadline_ns = BLOCK_V2_TIMEOUT_NS;

    if (ipc_call_v2(client->ep, &m) < 0)
        return -1;

    const int st = (int)(int64_t)m.words[0];
    if (st < 0)
    {
        errno = -st;
        return -1;
    }
    return 0;
}

int block_client_list(block_client_t *client, blk_list_t *out)
{
    mupix_ipc_msg_t m;

    if (!client || !out || !client->is_v2 || client->ep < 0 ||
        client->buf_fd < 0)
    {
        errno = EINVAL;
        return -1;
    }

    ipc_msg_init(&m, BLOCK_V2_IPC_PROTO);
    m.words[0] = block_v2_pack_req0(BLOCK_V2_OP_LIST, 0u);
    m.cap_fd = client->buf_fd;
    m.cap_rights = ACCESS_READ | ACCESS_WRITE;
    m.deadline_ns = BLOCK_V2_TIMEOUT_NS;

    if (ipc_call_v2(client->ep, &m) < 0)
        return -1;

    const int st = (int)(int64_t)m.words[0];
    if (st < 0)
    {
        errno = -st;
        return -1;
    }

    memcpy(out, client->buf, sizeof(*out));
    if (!blk_list_valid(out, BLK_LIST_MAX))
    {
        errno = EIO;
        return -1;
    }
    return (int)out->count;
}

int block_client_probe_v2(block_client_t *client)
{
    mupix_ipc_msg_t m;

    if (!client || !client->is_v2 || client->ep < 0)
    {
        errno = ENODEV;
        return -1;
    }

    ipc_msg_init(&m, BLOCK_V2_IPC_PROTO);
    m.words[0] = block_v2_pack_req0(BLOCK_V2_OP_QUERY, 0u);
    m.deadline_ns = BLOCK_V2_TIMEOUT_NS;

    if (ipc_call_v2(client->ep, &m) < 0)
        return -1;

    const int st = (int)(int64_t)m.words[0];
    if (st < 0)
    {
        errno = -st;
        return -1;
    }

    const uint32_t dev_id = block_v2_id_dev_id(m.words[3]);
    const uint32_t dev_gen = block_v2_id_dev_gen(m.words[3]);
    const uint32_t owner_gen = block_v2_id_owner_gen(m.words[3]);
    if (dev_id != client->dev_id || dev_gen != client->dev_gen ||
        owner_gen != client->owner_gen)
    {
        errno = ENODEV;
        return -1;
    }

    client->sector_size = (uint32_t)(m.words[1] & 0xFFFFFFFFu);
    client->flags = (uint32_t)(m.words[1] >> 32);
    client->sector_count = m.words[2];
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
