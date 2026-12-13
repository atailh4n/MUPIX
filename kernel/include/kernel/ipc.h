#ifndef KERNEL_IPC_H
#define KERNEL_IPC_H

#include <stdint.h>

/**
 * Synchronous message IPC over endpoint objects.
 *
 * An endpoint is an object (kernel/object.h) with a send wait queue and a
 * receive wait queue.  A message is four machine words (uintptr_t) passed
 * through registers; the words are staged in kernel task descriptors, so
 * the kernel never copies between two user address spaces.
 *
 * RIGHTS: the handle access mask is the capability:
 *   send  requires OBJECT_ACCESS_WRITE
 *   recv  requires OBJECT_ACCESS_READ
 *
 * A send completes when the message has been handed to a receiver's
 * kernel-side staging buffer (ipc_msg), before that receiver copies it to
 * its own user buffer.  A blocked sender stays blocked until a receiver
 * takes its message.
 *
 * This is IPC-1: no call/reply, no capability transfer, no shared memory,
 * no timeouts.
 */

/**
 * ipc_endpoint_create - Create an endpoint and install a handle
 *
 * The object is owned by the current uid with mode OBJECT_ACCESS_ALL and
 * the handle is inserted in the current task's table.  Returns the fd
 * (the handle value cast to int), or -1.
 */
int ipc_endpoint_create(void);

/**
 * ipc_send - Send four words to endpoint @fd
 *
 * If a receiver is waiting, the words go straight into its staging
 * buffer and it is woken.  Otherwise the sender stages the words itself
 * and blocks until a receiver takes them.  Returns 0 or -1 (bad handle,
 * or the endpoint was destroyed while blocked).
 */
int ipc_send(int fd, uintptr_t m0, uintptr_t m1, uintptr_t m2, uintptr_t m3);

/**
 * ipc_recv - Receive four words from endpoint @fd into @user_buf[4]
 *
 * @user_buf must be a writable user buffer of four machine words; it is
 * validated in the caller's context before blocking.  Returns 0 or -1
 * (bad handle/buffer, or the endpoint was destroyed while blocked).
 */
int ipc_recv(int fd, uintptr_t *user_buf);

#endif /* KERNEL_IPC_H */
