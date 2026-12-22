// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_IPC_H
#define KERNEL_IPC_H

#include <stddef.h>
#include <stdint.h>

#include <cred.h>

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
 * @mode is the permission for other credentials (0 = owner-only 0600,
 * otherwise the 07777 bits).  The object is owned by the caller's
 * euid/egid and the handle is inserted in the current task's table with
 * the full endpoint rights, then assigned the lowest free fd.  Returns
 * the fd, or -1.
 */
int ipc_endpoint_create(uint32_t mode);
int ipc_endpoint_status(struct object_header *obj);

/*
 * ENDPOINT_LIST metadata (task 02 §3.4): the endpoint table row without
 * any handle or credential.  @mode is the endpoint's permission bits for
 * other credentials and @type its object type name.
 */
typedef struct ipc_endpoint_info {
    uint32_t endpoint_id;
    uint32_t owner_pid;
    uint32_t mode;
    char type[16];
} ipc_endpoint_info_t;

/*
 * ipc_endpoint_enumerate - Snapshot one endpoint of the global table
 *
 * @index is a 0-based cursor; *@total receives the table size.  @out may
 * be NULL to read only the total.  Returns 0 or -ENOENT past the end.
 */
int ipc_endpoint_enumerate(uint32_t index, ipc_endpoint_info_t *out,
                           uint32_t *total);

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
 * ipc_kernel_call_cap - ipc_kernel_call() transferring capability @cap
 *
 * @cap is a descriptor in the CURRENT process's table (the call runs in its
 * context); the receiver gets it installed as a new descriptor, exactly
 * like a capability sent by send()/call().  Pass (uintptr_t)-1 for none.
 */
int ipc_kernel_call_cap(struct object_header *ep_obj, const uintptr_t msg[4],
                        uintptr_t cap, uintptr_t out[4]);

/**
 * ipc_kernel_call_cap_timeout - ipc_kernel_call_cap() with a deadline
 *
 * @timeout_ticks is relative on the scheduler tick (0 = wait forever).
 * A timed-out call returns -1 and the message is withdrawn from the
 * endpoint queues, so a capability staged with it is never delivered later.
 */
int ipc_kernel_call_cap_timeout(struct object_header *ep_obj,
                                const uintptr_t msg[4], uintptr_t cap,
                                uint32_t timeout_ticks, uintptr_t out[4]);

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

/**
 * ipc_abort_reply_v2_parts - Abort a detached IPC v2 pending reply
 *
 * Used by retire_other_threads() and ipc_abort_pending_reply() outside
 * sched_state_lock to wake a caller waiting on @token with -EPIPE.
 */
void ipc_abort_reply_v2_parts(struct object_header *ep_obj, uint64_t token);

/* ------------------------------------------------------------------ */
/* IPC v2 (MUPIX 0.7-A): fixed-width ABI, granular rights, timeout    */
/* ------------------------------------------------------------------ */

#define MUPIX_IPC_V2_VERSION      2u
#define MUPIX_IPC_RIGHTS_SAME     0xFFFFFFFFu
#define MUPIX_IPC_FLAG_NONBLOCK   (1u << 0)
#define MUPIX_IPC_FLAG_ABSTIME    (1u << 1)
/* recv only: (euid hint << 32) | pid in deadline_ns; see ipc_peer_cred() */
#define MUPIX_IPC_FLAG_PEER       (1u << 2)
#define MUPIX_IPC_FLAG_VALID_MASK (MUPIX_IPC_FLAG_NONBLOCK | MUPIX_IPC_FLAG_ABSTIME | MUPIX_IPC_FLAG_PEER)

/*
 * Cross-architecture 64-byte IPC v2 message envelope (shared ABI with
 * libc/include/ipc.h).  All fields are fixed-width with natural 8-byte
 * alignment and zero padding on i386, amd64 and riscv64.
 */
typedef struct mupix_ipc_msg
{
    uint32_t size;        /* offset 0:  must equal sizeof(mupix_ipc_msg_t) (64) */
    uint32_t version;     /* offset 4:  must equal MUPIX_IPC_V2_VERSION (2) */
    uint32_t flags;       /* offset 8:  MUPIX_IPC_FLAG_* */
    uint32_t proto;       /* offset 12: protocol / version / opcode tag */
    int32_t  cap_fd;      /* offset 16: capability fd in/out, or -1 */
    uint32_t cap_rights;  /* offset 20: subset mask or MUPIX_IPC_RIGHTS_SAME */
    uint64_t deadline_ns; /* offset 24: monotonic timeout/deadline ns (0 = inf) */
    uint64_t words[4];    /* offset 32..63: four 64-bit payload words */
} mupix_ipc_msg_t;

_Static_assert(sizeof(mupix_ipc_msg_t) == 64,
               "mupix_ipc_msg_t ABI size must be 64 bytes");

/**
 * ipc_send_v2 - One-way IPC v2 message (requires OBJECT_ACCESS_IPC_SEND)
 */
int ipc_send_v2(int ep_fd, const mupix_ipc_msg_t *user_msg);

/**
 * ipc_recv_v2 - Receive one IPC v2 message (requires OBJECT_ACCESS_IPC_RECV)
 */
int ipc_recv_v2(int ep_fd, mupix_ipc_msg_t *user_msg);

/**
 * ipc_call_v2 - Send a request (optionally with capability) and wait for reply
 *               in-place in @user_msg (requires OBJECT_ACCESS_IPC_CALL)
 */
int ipc_call_v2(int ep_fd, mupix_ipc_msg_t *user_msg);

/**
 * ipc_reply_v2 - Answer the outstanding IPC v2 call owed by this thread
 */
int ipc_reply_v2(const mupix_ipc_msg_t *user_msg);

/**
 * ipc_cancel - Cancel an active IPC v2 wait on thread @tid (-ECANCELED)
 */
int ipc_cancel(uint32_t tid);

/**
 * ipc_peer_cred - Kernel-certified sender snapshot of a received message
 *
 * Copies the immutable cred_info_t of the sender of the message this
 * thread received last.  The snapshot was taken when the message was
 * sent, so a later setuid() in the sender cannot change it.  @msg must be
 * a valid IPC v2 envelope (its header is checked) and @out a writable
 * cred_info_t.  Returns 0, -ENOENT when there is no message, or -errno.
 */
int ipc_peer_cred(const mupix_ipc_msg_t *user_msg, cred_info_t *out);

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

/** Object-referenced variants used by fd_read/fd_write (no fd TOCTOU). */
int ipc_endpoint_read_obj(struct object_header *ep_obj, void *buf, size_t len,
                          size_t *done);
int ipc_endpoint_write_obj(struct object_header *ep_obj, const void *buf,
                           size_t len, size_t *done);

#endif /* KERNEL_IPC_H */
