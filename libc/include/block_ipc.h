// SPDX-License-Identifier: GPL-2.0-only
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

/* ------------------------------------------------------------------ */
/* IPC v2 modular block-driver protocol (MUPIX 0.7-H, block.v2)        */
/*                                                                     */
/* Published per disk instance as /services/block.<dev_name> (e.g.     */
/* /services/block.vdb, /services/block.pci-00.04.0).  Accepts both    */
/* zero-copy DMA capabilities and plain SHM capabilities (bounced via  */
/* the driver's device-scoped DMA buffer), with overflow-safe offset   */
/* and length bounds checks against shm_size(cap_fd).                  */
/* ------------------------------------------------------------------ */

#define BLOCK_V2_IPC_PROTO    0x424C4B32u /* "BLK2" */
#define BLOCK_V2_SVC_PREFIX   "block."

#define BLOCK_V2_OP_QUERY     1u
#define BLOCK_V2_OP_READ      2u
#define BLOCK_V2_OP_WRITE     3u
#define BLOCK_V2_OP_FLUSH     4u
#define BLOCK_V2_OP_LIST      5u

#define BLOCK_V2_FLAG_RO      (1u << 0)
#define BLOCK_V2_FLAG_FLUSH   (1u << 1)

static inline uint64_t block_v2_pack_req0(uint32_t op, uint32_t sectors)
{
    return (uint64_t)op | ((uint64_t)sectors << 32);
}

static inline uint32_t block_v2_req_op(uint64_t word0)
{
    return (uint32_t)(word0 & 0xFFFFFFFFu);
}

static inline uint32_t block_v2_req_sectors(uint64_t word0)
{
    return (uint32_t)(word0 >> 32);
}

static inline uint64_t block_v2_pack_identity(uint32_t dev_id,
                                              uint32_t dev_gen,
                                              uint32_t owner_gen)
{
    return (uint64_t)(dev_id & 0xFFFFu) |
           ((uint64_t)(dev_gen & 0xFFFFu) << 16) |
           ((uint64_t)owner_gen << 32);
}

static inline uint32_t block_v2_id_dev_id(uint64_t word3)
{
    return (uint32_t)(word3 & 0xFFFFu);
}

static inline uint32_t block_v2_id_dev_gen(uint64_t word3)
{
    return (uint32_t)((word3 >> 16) & 0xFFFFu);
}

static inline uint32_t block_v2_id_owner_gen(uint64_t word3)
{
    return (uint32_t)(word3 >> 32);
}

/* ------------------------------------------------------------------ */
/* BLK_LIST: block device and partition enumeration (0.10, task 03 B4) */
/* ------------------------------------------------------------------ */
/*
 * BLOCK_V2_OP_LIST asks the block server which devices and partitions it
 * owns.  Request: words[0] = op, words[1..3] = 0, cap_fd = one SHM object
 * of at least sizeof(blk_list_t) bytes.  The server writes the header and
 * its entries into the object and replies:
 *
 *   words[0]  status   0 or a negative errno
 *   words[1]  count    number of entries written
 *
 * Entries are ordered: the whole disk first (index 0), then partitions in
 * table order.  @dev is the node basename (without "/dev/"), @index is 0
 * for the whole disk and 1..n for a partition.  GPT partitions carry
 * part_guid (raw on-disk mixed-endian bytes) and disk_guid; MBR carries
 * disk_sig (the 0x1B8 signature) and part_index (1..4 primary slot).
 * start_lba/nsect are in device sectors.
 */
#define BLK_LIST_MAGIC   0x424C4B4Cu /* "BLKL" */
#define BLK_LIST_VERSION 1u
#define BLK_DEV_NAME_MAX 32u
#define BLK_LIST_MAX     32u

#define BLK_INFO_FLAG_GPT      (1u << 0) /* entry came from a GPT */
#define BLK_INFO_FLAG_WRITABLE (1u << 1) /* device accepts writes */

typedef struct blk_dev_info {
    char     dev[BLK_DEV_NAME_MAX]; /* node basename, e.g. "vda1" */
    uint32_t index;      /* 0 = whole disk, 1..n = partition */
    uint32_t flags;      /* BLK_INFO_FLAG_* */
    uint32_t disk_sig;   /* MBR disk signature (0 on GPT) */
    uint32_t sector_size;
    uint8_t  part_guid[16]; /* GPT unique partition GUID (raw) */
    uint8_t  disk_guid[16]; /* GPT disk GUID (raw) */
    uint64_t start_lba;
    uint64_t nsect;
} blk_dev_info_t;

typedef struct blk_list {
    uint32_t magic;      /* BLK_LIST_MAGIC */
    uint32_t version;    /* BLK_LIST_VERSION */
    uint32_t count;      /* entries used */
    uint32_t entry_size; /* sizeof(blk_dev_info_t) */
    blk_dev_info_t entries[BLK_LIST_MAX];
} blk_list_t;

/* Does @list carry a complete, known-version list of @max entries? */
static inline int blk_list_valid(const blk_list_t *list, uint32_t max)
{
    if (!list || list->magic != BLK_LIST_MAGIC ||
        list->version != BLK_LIST_VERSION ||
        list->entry_size != sizeof(blk_dev_info_t))
        return 0;
    return list->count <= BLK_LIST_MAX && list->count <= max;
}

#endif /* BLOCK_IPC_H */
