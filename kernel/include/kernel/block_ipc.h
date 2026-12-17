/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_BLOCK_IPC_H
#define KERNEL_BLOCK_IPC_H

#include <stdint.h>

#include <kernel/block.h>

/**
 * Kernel-side client for the user-space block server (kernel/block/
 * block_ipc.c, protocol in libc/include/block_ipc.h).
 *
 * This is the "remote" block_device_t: read/write pack one request, hand it
 * to a transport callback and block until the reply arrives.  The callback
 * is the only part that knows how to reach the server; the kernel IPC
 * primitive it will use is ipc_kernel_call() (kernel/ipc/ipc.c), which
 * rendezvouses over an endpoint object the kernel holds directly and leaves
 * the four reply words in the caller's kernel-side message buffer.
 *
 * Nothing in this task attaches a server or switches the boot mount over to
 * it: the in-kernel driver keeps serving /disk.  The transport callback is
 * the deferred glue (it must also arrange for @buf to be shared with the
 * server, not just named in a message), and the host test drives the device
 * with a fake transport.
 */

/*
 * Transport callback: deliver one request and wait for its reply.
 *
 * @ctx:      caller state (an endpoint object, for the future glue)
 * @request:  four request words already packed (op, lba_hi, lba_lo, count)
 * @reply:    four reply words, filled by the callback from the server
 * @buf:      the data buffer: filled on a READ, consumed on a WRITE
 * @len:      bytes, count * sector_size
 * @is_write: non-zero for a WRITE
 *
 * Returns 0 when the exchange completed (the reply still has to be
 * checked), or a negative value when no reply was obtained.
 */
typedef int (*block_remote_call_fn)(void *ctx, const uintptr_t request[4],
                                    uintptr_t reply[4], void *buf,
                                    uint32_t len, int is_write);

typedef struct block_remote
{
    block_device_t block;
    block_remote_call_fn call;
    void *ctx;
    uint32_t requests;   /* completed exchanges */
    uint32_t failures;   /* transport or device errors */
} block_remote_t;

/**
 * block_remote_init - Fill and register a remote block device
 * @remote:       descriptor to initialize
 * @name:         device name in the block list, e.g. "rda"
 * @sector_size:  geometry of the server's device (power of two)
 * @sector_count: geometry of the server's device
 * @call:         transport callback (must not be NULL)
 * @ctx:          passed to @call
 *
 * The descriptor must stay alive for the lifetime of the kernel, like any
 * other registered block device.  Returns BLOCK_OK, BLOCK_ERR_INVALID or
 * BLOCK_ERR_DUPLICATE.
 */
int block_remote_init(block_remote_t *remote, const char *name,
                      uint32_t sector_size, uint64_t sector_count,
                      block_remote_call_fn call, void *ctx);

#endif /* KERNEL_BLOCK_IPC_H */
