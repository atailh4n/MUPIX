// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libc/include/blockclient.h
#ifndef BLOCKCLIENT_H
#define BLOCKCLIENT_H

#include <stdint.h>
#include <block_ipc.h>

/*
 * Client side of the block.v2 IPC v2 protocol (libc/include/block_ipc.h).
 *
 * A block_client_t owns one DMA (or plain SHM) transfer buffer and speaks
 * BLOCK_V2_IPC_PROTO over ipc_call_v2() with bounded timeouts, server-death
 * wakeup (-EPIPE), and (dev_id, dev_gen, owner_gen) identity enforcement.
 *
 * Both /services/block (blksrv) and standalone modular drivers
 * (/services/block.<dev>) speak the same block.v2 protocol.
 */
typedef struct block_client {
    int ep;                 /* block-server endpoint descriptor */
    int owns_ep;            /* 1 when ep came from service_open() */
    int is_v2;              /* 1 when using BLOCK_V2_IPC_PROTO (IPC v2) */
    int buf_fd;             /* DMA or SHM buffer handle sent with each request */
    uint8_t *buf;           /* the same buffer, mapped */
    uint32_t buf_size;      /* buffer size (BLOCK_IPC_MAX_BYTES) */
    uint32_t sector_size;   /* from QUERY */
    uint64_t sector_count;  /* from QUERY */
    uint32_t dev_id;        /* v2 device id */
    uint32_t dev_gen;       /* v2 device generation (low 16 bits) */
    uint32_t owner_gen;     /* v2 ownership generation */
    uint32_t flags;         /* BLOCK_V2_FLAG_* */
} block_client_t;

/*
 * Connect to a block.v2 server on caller-owned endpoint @ep and query its
 * geometry and device identity.  block_client_close() does not close @ep.
 */
int block_client_init(block_client_t *client, int ep);

/*
 * Discover the default block service (/services/block) using block.v2.
 * block_client_close() closes the endpoint.
 */
int block_client_init_service(block_client_t *client);

/*
 * Connect to a named block.v2 service (e.g. "block", "block.vda",
 * "block.pci-00.04.0") speaking BLOCK_V2_IPC_PROTO.
 * Prefers a zero-copy DMA buffer when privileged, falling back to plain SHM.
 */
int block_client_init_v2(block_client_t *client, const char *service_name);

/* Read @count sectors at @lba into @dst (0 or -1 with errno). */
int block_client_read(block_client_t *client, uint64_t lba, uint32_t count,
                      void *dst);

/* Write @count sectors at @lba from @src (0 or -1 with errno). Never retried. */
int block_client_write(block_client_t *client, uint64_t lba, uint32_t count,
                       const void *src);

/* Flush write cache (BLOCK_V2_OP_FLUSH). */
int block_client_flush(block_client_t *client);

/*
 * Enumerate the server's devices and partitions (BLOCK_V2_OP_LIST) into
 * @out.  Returns the entry count or -1 with errno.
 */
int block_client_list(block_client_t *client, blk_list_t *out);

/*
 * Verify an IPC v2 block connection is still bound to the same live driver
 * generation (issues BLOCK_V2_OP_QUERY).  Returns 0 if healthy, -1 on error
 * (EPIPE/ENODEV when the driver exited or was rebound).
 */
int block_client_probe_v2(block_client_t *client);

/* Unmap and release the buffer, and the endpoint when owned. */
void block_client_close(block_client_t *client);

#endif /* BLOCKCLIENT_H */
