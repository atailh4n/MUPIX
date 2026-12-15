// libc/include/blockclient.h
#ifndef BLOCKCLIENT_H
#define BLOCKCLIENT_H

#include <stdint.h>

/*
 * Client side of the block-server protocol (libc/include/block_ipc.h).
 *
 * A block_client_t owns one DMA buffer and talks to blksrv over an
 * inherited endpoint descriptor.  It is the user-space counterpart of the
 * kernel's block_remote_t: FAT32 (or any other in-process filesystem) can
 * sit on top of it through an ordinary block_device_t.
 *
 * One client per endpoint: the protocol has no request tag, so two
 * processes sharing the endpoint at the same time could steal each
 * other's replies.  The endpoints are inherited descriptors, so the
 * convention is one active client at a time (the shell runs programs
 * sequentially).
 *
 * Not thread-safe.
 */
typedef struct block_client {
    int ep;                 /* block-server endpoint descriptor */
    int buf_fd;             /* DMA buffer handle sent with each request */
    uint8_t *buf;           /* the same buffer, mapped */
    uint32_t buf_size;      /* DMA buffer size (BLOCK_IPC_MAX_BYTES) */
    uint32_t sector_size;   /* from QUERY */
    uint64_t sector_count;  /* from QUERY */
} block_client_t;

/*
 * Connect to the server on @ep and query the geometry.  Allocates and maps
 * the DMA buffer (root only, like every DMA capability).  Returns 0 or -1
 * with errno set.
 */
int block_client_init(block_client_t *client, int ep);

/* Read @count sectors at @lba into @dst (0 or -1 with errno). */
int block_client_read(block_client_t *client, uint64_t lba, uint32_t count,
                      void *dst);

/* Write @count sectors at @lba from @src (0 or -1 with errno). */
int block_client_write(block_client_t *client, uint64_t lba, uint32_t count,
                       const void *src);

/* Unmap and release the DMA buffer.  The endpoint descriptor is not ours. */
void block_client_close(block_client_t *client);

#endif /* BLOCKCLIENT_H */
