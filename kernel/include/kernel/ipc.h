/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_IPC_H
#define KERNEL_IPC_H

#include <stddef.h>
#include <stdint.h>

struct object_header;
struct sched_task;

/**
 * Synchronous message IPC over endpoint objects.
 *
 * An endpoint is an object (kernel/object.h) with a send wait queue, a
 * receive wait queue and a reply wait queue.  A message is four machine
 * words (uintptr_t) passed through registers; the words are staged in
 * kernel task descriptors, so the kernel never copies between two user
 * address spaces.
 *
 * RIGHTS: the handle access mask is the capability:
 *   send  requires OBJECT_ACCESS_WRITE
 *   recv  requires OBJECT_ACCESS_READ
 *   call  requires OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE
 *   reply needs no handle (it answers the call recorded in the task)
 *
 * A send completes when the message has been handed to a receiver's
 * kernel-side staging buffer (ipc_msg), before that receiver copies it to
 * its own user buffer.  A blocked sender stays blocked until a receiver
 * takes its message.
 *
 * CALL/REPLY (IPC-2)
 *  call() delivers like send(), then waits for a reply.  The receiver that
 *  takes the message becomes the caller's server: its TCB records the
 *  caller in ipc_reply_to, and it may not recv() again until it replies
 *  (recv returns -1), so the caller cannot be lost.  reply() copies four
 *  words into the caller and wakes it.  If the server exits while it owes
 *  a reply, the caller is woken with an error.
 *
 * CAPABILITY TRANSFER (IPC-2)
 *  send() can carry one capability, named by an fd in the sender's table.
 *  At handoff the object and the sender's granted access are copied into the
 *  receiver's table as a new handle, and that handle is installed as a new fd
 *  delivered through recv()'s cap_out.  The sender's fd is unchanged.  If the
 *  transfer fails (invalid fd, full receiver table) the message is NOT
 *  delivered and the sender gets -1.  Rights reduction and multiple
 *  capabilities per message are later work.
 *
 * Out of scope here: timeouts and automatic rights reduction while
 * transferring (a handle can be restricted first with the restrict
 * syscall, IPC-3).
 */

/**
 * ipc_endpoint_create - Create an endpoint and install a descriptor
 *
 * The object is owned by the current uid with mode OBJECT_ACCESS_ALL and
 * the handle is inserted in the current task's table, then assigned the
 * lowest free fd.  Returns the fd, or -1.
 */
int ipc_endpoint_create(void);

/**
 * ipc_send - Send four words plus an optional capability to endpoint @fd
 *
 * @cap is an fd in the sender's table, or (uintptr_t)-1 for none.  If a
 * receiver is waiting, the words go straight into its staging buffer, the
 * capability is installed in its table as a new fd and it is woken.
 * Otherwise the sender stages everything and blocks until a receiver takes
 * it.  Returns 0, or -1 (bad fd, capability transfer failed, or the
 * endpoint was destroyed while blocked).
 */
int ipc_send(int fd, uintptr_t m0, uintptr_t m1, uintptr_t m2, uintptr_t m3,
             uintptr_t cap);

/**
 * ipc_recv - Receive four words from endpoint @fd into @user_buf[4]
 *
 * @user_buf must be a writable user buffer of four machine words and
 * @cap_out a writable user int; both are validated in the caller's context
 * before blocking.  *cap_out receives the transferred fd or -1.
 *
 * A task that owes a reply (ipc_reply_to set) may not recv: it returns -1
 * until it replies.  Returns 0 or -1 (bad fd/buffer, or the endpoint
 * was destroyed while blocked).
 */
int ipc_recv(int fd, uintptr_t *user_buf, int *cap_out);

/**
 * ipc_call - Send four words to @fd and wait for the server's reply
 *
 * @out_buf must be a writable user buffer of four machine words; it is
 * validated before anything is sent.  Delivers like ipc_send() (no
 * capability transfer) and blocks until the receiver replies.  On success
 * the reply words are copied to @out_buf and 0 is returned; -1 means the
 * server exited without replying (or the endpoint was destroyed).
 */
int ipc_call(int fd, uintptr_t m0, uintptr_t m1, uintptr_t m2, uintptr_t m3,
             uintptr_t *out_buf);

/**
 * ipc_kernel_call - Call an endpoint object the kernel holds directly
 * @ep_obj: endpoint object (the caller holds a reference)
 * @msg:    four request words
 * @out:    receives the four reply words
 *
 * The kernel-initiated form of ipc_call(): no descriptor table is
 * involved, so a kernel task (or a kernel path running in a user task's
 * context) can rendezvous with a server that holds a handle to the same
 * endpoint.  The server sees an ordinary call message -- recv() then
 * reply() -- and reply() wakes this caller.  Blocks the caller exactly
 * like ipc_call(); no spinlock is held across the block (the endpoint lock
 * is dropped before the context switch, see kernel/ipc/ipc.c).
 *
 * Returns 0 with @out filled, or -1 (bad object/type, or the server exited
 * without replying).
 */
int ipc_kernel_call(struct object_header *ep_obj, const uintptr_t msg[4],
                    uintptr_t out[4]);

/**
 * ipc_reply - Answer the call this task received
 *
 * Copies four words into the caller and wakes it.  Returns 0, or -1 when
 * this task owes no reply.
 */
int ipc_reply(uintptr_t m0, uintptr_t m1, uintptr_t m2, uintptr_t m3);

/**
 * ipc_abort_pending_reply - Abort any reply owed by exiting task @t
 *
 * Safely wakes the waiting caller on the saved endpoint's reply_waiters
 * queue without dereferencing a possibly-reaped caller task.
 */
void ipc_abort_pending_reply(struct sched_task *t);

/**
 * ipc_abort_reply_parts - Abort a detached pending reply outside sched lock
 *
 * Used by retire_other_threads() after detaching (caller, tid, ep_obj) from
 * a retired thread under sched_state_lock.
 */
void ipc_abort_reply_parts(struct sched_task *caller, uint32_t caller_tid,
                           struct object_header *ep_obj);

/*
 * ENDPOINTS AS FILE DESCRIPTORS (read/write)
 *
 * An endpoint handle can also be used with the ordinary descriptor
 * calls, which is what lets a program talk to a server without any
 * extra ABI:
 *
 *   write(fd, buf, len)   requires OBJECT_ACCESS_WRITE.  The buffer is
 *                         split into messages: word0 = chunk length,
 *                         words1..3 = up to IPC_MSG_PAYLOAD_MAX payload
 *                         bytes.  Each message is sent synchronously
 *                         (ipc_send blocks until a receiver takes it).
 *                         Returns the total byte count, or a negative
 *                         errno; a failure after some bytes were
 *                         delivered reports the partial count instead
 *                         (a short write), exactly like a device.
 *
 *   read(fd, buf, len)    requires OBJECT_ACCESS_READ.  Blocks for ONE
 *                         message, then copies word0 payload bytes from
 *                         words1..3 into buf.  There is no message
 *                         truncation: word0 > len (or a malformed
 *                         word0 > IPC_MSG_PAYLOAD_MAX) is -EINVAL and
 *                         the message is consumed.  Returns word0.
 *
 * A capability carried by a message has no place to go through read(2),
 * so the received fd is closed (the console protocol never transfers
 * capabilities).  close() is generic; lseek() is -ESPIPE, fstat() is
 * -EBADF and getdents64() is -ENOTDIR on an endpoint (none of them has a
 * meaning for a message queue), and O_NONBLOCK is accepted by fcntl but
 * endpoint I/O stays blocking.
 *
 * The message layout is shared user/kernel ABI: one machine word of
 * length followed by the payload words.  On i386 one message carries
 * 12 payload bytes, on riscv64 24 (three 8-byte words).
 */
#define IPC_MSG_PAYLOAD_MAX (3 * sizeof(uintptr_t))

struct object_type;

/** endpoint_object_type - The endpoint type descriptor (kernel/ipc/ipc.c). */
struct object_type *endpoint_object_type(void);

/** ipc_endpoint_read - read(2) on an endpoint fd (see above). */
int ipc_endpoint_read(int fd, void *buf, size_t len, size_t *done);

/** ipc_endpoint_write - write(2) on an endpoint fd (see above). */
int ipc_endpoint_write(int fd, const void *buf, size_t len, size_t *done);

#endif /* KERNEL_IPC_H */
