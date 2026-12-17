// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <block_ipc.h>
#include <kernel/block_ipc.h>

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/*
 * Remote block device: the kernel half of the block-server protocol.
 *
 * read/write validate the request, pack the four protocol words, invoke the
 * transport callback (deferred: see kernel/block_ipc.h) and check the reply.
 * The callback blocks, so this driver must never be called with a spinlock
 * held -- block_read/block_write themselves take none, and the VFS call
 * sites hold only sleeping-unsafe filesystem locks of their own process,
 * never a lock the server needs (the server does not use the VFS).
 */

static int remote_io(block_device_t *block, uint64_t lba, uint32_t count,
                     void *buf, bool is_write)
{
    block_remote_t *remote = block->driver_data;
    uintptr_t request[4];
    uintptr_t reply[4];
    uint32_t len;
    intptr_t status;
    int rc;

    if (!remote || !remote->call)
        return BLOCK_ERR_INVALID;

    if (count == 0)
        return BLOCK_OK;

    /* One request never exceeds the server's accepted transfer size. */
    if ((uint64_t)count * block->sector_size > BLOCK_IPC_MAX_BYTES)
        return BLOCK_ERR_RANGE;

    len = count * block->sector_size;

    request[BLOCK_REQ_OP] = is_write ? BLOCK_OP_WRITE : BLOCK_OP_READ;
    request[BLOCK_REQ_LBA_HI] = (uintptr_t)(lba >> 32);
    request[BLOCK_REQ_LBA_LO] = (uintptr_t)(uint32_t)lba;
    request[BLOCK_REQ_COUNT] = (uintptr_t)count;

    reply[0] = reply[1] = reply[2] = reply[3] = 0;

    rc = remote->call(remote->ctx, request, reply, buf, len, is_write ? 1 : 0);
    if (rc < 0)
    {
        remote->failures++;
        return BLOCK_ERR_IO;
    }

    remote->requests++;

    status = (intptr_t)reply[BLOCK_REP_STATUS];
    if (status < 0)
    {
        remote->failures++;
        return (int)status;
    }

    if ((uintptr_t)reply[BLOCK_REP_BYTES] != (uintptr_t)len)
    {
        remote->failures++;
        return BLOCK_ERR_IO;
    }

    return BLOCK_OK;
}

static int remote_read(block_device_t *block, uint64_t lba, uint32_t count,
                       void *buf)
{
    return remote_io(block, lba, count, buf, false);
}

static int remote_write(block_device_t *block, uint64_t lba, uint32_t count,
                        const void *buf)
{
    return remote_io(block, lba, count, (void *)buf, true);
}

int block_remote_init(block_remote_t *remote, const char *name,
                      uint32_t sector_size, uint64_t sector_count,
                      block_remote_call_fn call, void *ctx)
{
    if (!remote || !name || !call)
        return BLOCK_ERR_INVALID;

    memset(remote, 0, sizeof(*remote));
    remote->block.name = name;
    remote->block.sector_size = sector_size;
    remote->block.sector_count = sector_count;
    remote->block.read = remote_read;
    remote->block.write = remote_write;
    remote->block.driver_data = remote;
    remote->call = call;
    remote->ctx = ctx;

    return block_register(&remote->block);
}
