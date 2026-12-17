/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libc/include/block_ipc.h
#ifndef BLOCK_IPC_H
#define BLOCK_IPC_H

#include <stdint.h>

/*
 * Block-server protocol (user/blksrv, user/blktest; sdk/ABI.md section 6.7).
 *
 * The server is a normal user process that owns a block device capability
 * (/devices/hda on ATA, /devices/vda on virtio-blk).  The shell starts it and
 * the server publishes its endpoint as /services/block; clients discover it
 * with service_open("block", ...) (libc/include/blockclient.h does this for
 * them).  The old fixed descriptor is gone: nothing is inherited.
 *
 * MESSAGE PAIR
 *   request  client -> server, send(ep, op, lba_hi, lba_lo, count, cap)
 *   reply    server -> client, send(ep, status, bytes, value0, value1, -1)
 *
 * The capability is the data buffer: a DMA buffer (dma_create 79) for
 * READ/WRITE, -1 for QUERY.  The client maps it with shm_map (34), sends the
 * descriptor with the request, waits for the reply and reads the data from
 * its own mapping.  The server maps the received handle, performs the I/O,
 * replies, unmaps and closes it.
 *
 * send/recv (not call/reply) are used because call() cannot carry a
 * capability.  The endpoint is a rendezvous, so the server handles one
 * request at a time and requests from several clients are serialized.
 *
 * REQUEST WORDS
 *   word0  op          BLOCK_OP_*
 *   word1  lba_hi      bits 32..63 of the 64-bit LBA
 *   word2  lba_lo      bits 0..31
 *   word3  count       sectors; count * sector_size <= BLOCK_IPC_MAX_BYTES
 *
 * REPLY WORDS
 *   word0  status      0 on success, a negative errno (Linux numbers)
 *   word1  bytes       READ/WRITE: bytes transferred
 *                      QUERY: the device's sector size
 *   word2  value0      QUERY: sector count, low 32 bits (0 otherwise)
 *   word3  value1      QUERY: sector count, high 32 bits (0 otherwise)
 *
 * BUFFER REQUIREMENTS
 *   The server maps the whole received object.  The buffer must be at
 *   least count * sector_size bytes; the server bounds a request at
 *   BLOCK_IPC_MAX_BYTES but cannot learn the object's size (there is no
 *   size query), so a client that lies about count can make the server
 *   write past its mapping.
 *
 *   virtio-blk needs the buffer's physical address for its descriptor, so
 *   the server requires a DMA buffer there (dma_phys succeeds).  ATA PIO
 *   copies through the CPU and accepts any shm handle.
 *
 * ERRORS (reply status)
 *   -ENODEV   the server has no block device
 *   -EINVAL   malformed request, missing buffer, or non-DMA buffer on virtio
 *   -EIO      the device reported an error
 *   -ERANGE   count * sector size exceeds the transfer cap
 */
/* Operations. */
#define BLOCK_OP_READ  1
#define BLOCK_OP_WRITE 2
#define BLOCK_OP_QUERY 3

/* Request word indices. */
#define BLOCK_REQ_OP     0
#define BLOCK_REQ_LBA_HI 1
#define BLOCK_REQ_LBA_LO 2
#define BLOCK_REQ_COUNT  3

/* Reply word indices. */
#define BLOCK_REP_STATUS 0
#define BLOCK_REP_BYTES  1
#define BLOCK_REP_VALUE0 2
#define BLOCK_REP_VALUE1 3

/* Largest request the server accepts (its DMA buffer is 64 KiB). */
#define BLOCK_IPC_MAX_BYTES (64u * 1024u)

/* Assemble a 64-bit LBA from the two request words. */
static inline uint64_t block_ipc_lba(uintptr_t lba_hi, uintptr_t lba_lo)
{
    return ((uint64_t)lba_hi << 32) | (uint32_t)lba_lo;
}

#endif /* BLOCK_IPC_H */
