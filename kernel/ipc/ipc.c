// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/ipc.h>

#include <kernel/errno.h>
#include <kernel/fd.h>
#include <kernel/object.h>
#include <kernel/sched.h>
#include <kernel/syscall.h>
#include <kernel/task.h>

#include <arch/paging.h>
#include <arch/spinlock.h>
#include <string.h>

/*
 * Endpoint objects and synchronous message IPC.
 *
 * LOCKING
 *  One spinlock per endpoint protects its wait queues and the
 *  check/act decision ("is a peer waiting?").  The wait-queue lists
 *  themselves are protected by sched_state_lock (see sched.h), so the
 *  order is always
 *
 *      endpoint lock -> sched_state_lock
 *
 *  The endpoint lock is NEVER held across sched_schedule(): a blocking
 *  operation enqueues itself (sched_block_prepare), drops the endpoint
 *  lock, and only then switches (sched_block_finish).  A lock held across
 *  a switch would deadlock this CPU against the next task.
 *
 *  reply() takes the endpoint lock of the endpoint it received the call
 *  on.  That endpoint is kept referenced in ipc_reply_object for as long
 *  as the reply is owed, so the lock and the reply queue cannot disappear.
 *
 * MESSAGE COPY
 *  Words are staged in the sender's or receiver's task descriptor
 *  (ipc_msg), which is kernel memory in every address space.  Only the
 *  final copy to the receiver's user buffer touches user memory, in the
 *  receiver's own context (SUM bracketed on riscv64).
 *
 * CALL/REPLY
 *  A caller is an ordinary sender whose message is flagged ipc_call.  A
 *  receiver that takes it records the caller in ipc_reply_to (and moves
 *  the caller from the sender queue to the reply queue) instead of waking
 *  it.  reply() copies the words into the caller's ipc_msg and wakes it.
 *  The caller's call() then copies ipc_msg to out_buf.
 *
 * CAPABILITY TRANSFER
 *  send() carries one handle.  At handoff the sender's slot is resolved to
 *  its object and granted access, one reference is taken, and a handle
 *  with the SAME grant is inserted in the receiver's table.  The receiver
 *  picks the handle up from its TCB when recv resumes.  A failed transfer
 *  aborts the delivery: the sender is returned/woken with -1.
 */

typedef struct endpoint_body
{
    spinlock_t lock;
    wait_queue_t senders;
    wait_queue_t receivers;
    wait_queue_t reply_waiters; /* callers waiting for our reply */
} endpoint_body_t;

static void endpoint_destroy(object_header_t *object);

static object_type_t endpoint_type_desc = {
    .name = "endpoint",
    .parse = NULL, /* an endpoint cannot contain a path */
    .destroy = endpoint_destroy,
};

object_type_t *endpoint_object_type(void)
{
    return &endpoint_type_desc;
}

/*
 * Wake every blocked peer with an error so nobody blocks forever on a
 * dead endpoint.  Called at ref_count == 0 (last handle closed or the
 * owning handle table destroyed).
 */
static void endpoint_destroy(object_header_t *object)
{
    endpoint_body_t *ep = object_body(object);
    sched_task_t *t;
    uint32_t flags;

    if (!ep)
        return;

    spin_lock_irqsave(&ep->lock, &flags);

    while ((t = sched_wq_pop(&ep->senders)) != NULL)
        sched_wake(t, -1);
    while ((t = sched_wq_pop(&ep->receivers)) != NULL)
        sched_wake(t, -1);
    while ((t = sched_wq_pop(&ep->reply_waiters)) != NULL)
        sched_wake(t, -1);

    spin_unlock_irqrestore(&ep->lock, flags);
}

int ipc_endpoint_create(void)
{
    task_t *current = task_get_current();
    object_security_t security;
    object_header_t *object;
    endpoint_body_t *ep;
    int fd;

    if (!current)
        return -1;

    /*
     * Owner-only by default: a root-owned service published under /services
     * cannot be opened by an unprivileged UID to impersonate the server or
     * siphon DMA capabilities.
     */
    security.owner_id = current->proc->uid;
    security.mode = 0;

    object = object_create(&endpoint_type_desc, sizeof(endpoint_body_t),
                           &security);
    if (!object)
        return -1;

    /* object_create() zeroes the body: unlocked lock, empty queues. */
    ep = object_body(object);
    ep->lock = (spinlock_t)SPINLOCK_INIT;
    ep->senders = (wait_queue_t)WAIT_QUEUE_INIT;
    ep->receivers = (wait_queue_t)WAIT_QUEUE_INIT;
    ep->reply_waiters = (wait_queue_t)WAIT_QUEUE_INIT;

    fd = fd_install_object(object, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE);
    if (fd < 0)
    {
        object_dereference(object);
        return -1;
    }

    return fd;
}

/*
 * Resolve @fd to a REFERENCED endpoint object, requiring @access on the
 * handle.  Caller must object_dereference() the returned object.
 */
static object_header_t *endpoint_object_from_fd(int fd, uint32_t access)
{
    object_header_t *object = fd_get_object(fd, access);

    if (!object)
        return NULL;
    if (object->type != &endpoint_type_desc)
    {
        object_dereference(object);
        return NULL;
    }

    return object;
}

int ipc_send(int fd, uintptr_t m0, uintptr_t m1, uintptr_t m2, uintptr_t m3,
             uintptr_t cap)
{
    object_header_t *ep_obj = endpoint_object_from_fd(fd, OBJECT_ACCESS_WRITE);
    endpoint_body_t *ep = ep_obj ? object_body(ep_obj) : NULL;
    sched_task_t *self = sched_get_current();
    sched_task_t *receiver;
    uint32_t flags;
    int cap_handle;
    int status;

    if (!ep || !self)
    {
        object_dereference(ep_obj);
        return -1;
    }

    spin_lock_irqsave(&ep->lock, &flags);

    receiver = sched_wq_pop(&ep->receivers);
    if (receiver)
    {
        /* Capability first: a failed transfer must not deliver anything. */
        if (fd_capability_transfer(self, (int)cap, receiver,
                                   &cap_handle) < 0)
        {
            /*
             * Nothing was delivered: put the receiver back so it keeps
             * waiting for the next message (it was only popped to try the
             * transfer).  FIFO position is not part of the contract.
             */
            sched_wq_append(&ep->receivers, receiver);
            spin_unlock_irqrestore(&ep->lock, flags);
            object_dereference(ep_obj);
            return -1;
        }

        receiver->ipc_msg[0] = m0;
        receiver->ipc_msg[1] = m1;
        receiver->ipc_msg[2] = m2;
        receiver->ipc_msg[3] = m3;
        receiver->ipc_cap_handle = cap_handle;
        receiver->ipc_call = 0;
        sched_wake(receiver, 0);
        spin_unlock_irqrestore(&ep->lock, flags);
        object_dereference(ep_obj);
        return 0; /* handed off: the receiver may not have copied it yet */
    }

    /* No receiver: stage in our own descriptor and block as a sender. */
    self->ipc_msg[0] = m0;
    self->ipc_msg[1] = m1;
    self->ipc_msg[2] = m2;
    self->ipc_msg[3] = m3;
    self->ipc_cap = cap;
    self->ipc_call = 0;

    sched_block_prepare(&ep->senders);
    spin_unlock_irqrestore(&ep->lock, flags);

    status = sched_block_finish();
    object_dereference(ep_obj);
    return status;
}

/*
 * Receive one message into KERNEL memory: @msg is a four-word buffer and
 * @cap_out a kernel int, neither validated against a user address space.
 * This is the blocking protocol shared by ipc_recv() and the descriptor
 * read path (ipc_endpoint_read).
 */
static int ipc_recv_words(int fd, uintptr_t msg[4], int *cap_out)
{
    sched_task_t *self = sched_get_current();
    object_header_t *ep_obj;
    endpoint_body_t *ep;
    sched_task_t *sender;
    uint32_t flags;
    int status;
    int cap_handle;

    if (!self || !msg || !cap_out)
        return -1;

    /*
     * We owe a reply: taking another message could strand the caller we
     * already have.  Refuse until reply() clears ipc_reply_to.
     */
    if (self->ipc_reply_to)
        return -1;

    ep_obj = endpoint_object_from_fd(fd, OBJECT_ACCESS_READ);
    ep = ep_obj ? object_body(ep_obj) : NULL;
    if (!ep)
    {
        object_dereference(ep_obj);
        return -1;
    }

    spin_lock_irqsave(&ep->lock, &flags);

    for (;;)
    {
        sender = sched_wq_pop(&ep->senders);
        if (!sender)
            break;

        /* Transfer the capability before committing the message. */
        if (fd_capability_transfer(sender, (int)sender->ipc_cap, self,
                                   &cap_handle) < 0)
        {
            sched_wake(sender, -1);
            continue;
        }

        for (int i = 0; i < 4; i++)
            self->ipc_msg[i] = sender->ipc_msg[i];
        self->ipc_cap_handle = cap_handle;

        if (sender->ipc_call)
        {
            /*
             * A call: keep the caller blocked (not woken) and record it as
             * our outstanding reply.  The endpoint reference keeps the
             * reply queue alive until we answer.
             */
            self->ipc_reply_to = sender;
            self->ipc_reply_tid = sender->pid;
            self->ipc_reply_object = ep_obj;
            object_reference(ep_obj);
            sched_wq_append(&ep->reply_waiters, sender);
        }
        else
        {
            sched_wake(sender, 0);
        }

        spin_unlock_irqrestore(&ep->lock, flags);

        for (int i = 0; i < 4; i++)
            msg[i] = self->ipc_msg[i];
        *cap_out = self->ipc_cap_handle;
        object_dereference(ep_obj);
        return 0;
    }

    /*
     * Nobody to take from: block as a receiver.  The sender that wakes us
     * fills self->ipc_msg (and the capability) before sched_wake(), so
     * after resume the message is already in kernel memory.
     */
    self->ipc_user_buf = msg;
    self->ipc_cap_out = cap_out;
    sched_block_prepare(&ep->receivers);
    spin_unlock_irqrestore(&ep->lock, flags);

    status = sched_block_finish();
    msg = self->ipc_user_buf; /* survives the switch on our stack/desc */
    cap_out = self->ipc_cap_out;
    self->ipc_user_buf = NULL;
    self->ipc_cap_out = NULL;
    object_dereference(ep_obj);

    if (status < 0)
        return -1;

    for (int i = 0; i < 4; i++)
        msg[i] = self->ipc_msg[i];
    *cap_out = self->ipc_cap_handle;
    return 0;
}

int ipc_recv(int fd, uintptr_t *user_buf, int *cap_out)
{
    uintptr_t msg[4];
    int cap = -1;

    if (!user_buf || !cap_out)
        return -1;

    /* Validate once, in the receiver's own context, before blocking. */
    if (!paging_user_range_ok((uintptr_t)user_buf, sizeof(uintptr_t) * 4, true))
        return -1;
    if (!paging_user_range_ok((uintptr_t)cap_out, sizeof(int), true))
        return -1;

    if (ipc_recv_words(fd, msg, &cap) < 0)
        return -1;

    /*
     * Fault-safe user copies: another thread could unmap user_buf or cap_out
     * while we slept in ipc_recv_words().  Close any transferred capability
     * on fault so it never leaks.
     */
    if (copy_to_user(user_buf, msg, sizeof(msg)) < 0 ||
        copy_to_user(cap_out, &cap, sizeof(cap)) < 0)
    {
        if (cap >= 0)
            fd_close(cap);
        return -1;
    }
    return 0;
}

/*
 * Call/reply core shared by ipc_call() (a user caller naming an fd) and
 * ipc_kernel_call() (a kernel caller holding the endpoint object).
 *
 * @ep_obj must be an endpoint object with a live caller interest; the
 * endpoint lock is held until the caller is on the reply queue, so the
 * server cannot reply early.  The reply words end up in the caller's
 * ipc_msg.  The caller is responsible for any user-buffer validation.
 */
static int ipc_call_words(object_header_t *ep_obj, uintptr_t m0, uintptr_t m1,
                          uintptr_t m2, uintptr_t m3)
{
    endpoint_body_t *ep;
    sched_task_t *self = sched_get_current();
    sched_task_t *receiver;
    uint32_t flags;

    if (!ep_obj || ep_obj->type != &endpoint_type_desc || !self)
        return -1;

    ep = object_body(ep_obj);
    if (!ep)
        return -1;

    spin_lock_irqsave(&ep->lock, &flags);

    receiver = sched_wq_pop(&ep->receivers);
    if (receiver)
    {
        receiver->ipc_msg[0] = m0;
        receiver->ipc_msg[1] = m1;
        receiver->ipc_msg[2] = m2;
        receiver->ipc_msg[3] = m3;
        receiver->ipc_cap_handle = -1; /* call carries no capability */
        receiver->ipc_call = 0;
        receiver->ipc_reply_to = self;
        receiver->ipc_reply_tid = self->pid;
        receiver->ipc_reply_object = ep_obj;
        object_reference(ep_obj);
        sched_wake(receiver, 0);

        sched_block_prepare(&ep->reply_waiters);
        spin_unlock_irqrestore(&ep->lock, flags);
    }
    else
    {
        self->ipc_msg[0] = m0;
        self->ipc_msg[1] = m1;
        self->ipc_msg[2] = m2;
        self->ipc_msg[3] = m3;
        self->ipc_cap = (uintptr_t)-1;
        self->ipc_call = 1;

        sched_block_prepare(&ep->senders);
        spin_unlock_irqrestore(&ep->lock, flags);
    }

    return sched_block_finish();
}

int ipc_call(int fd, uintptr_t m0, uintptr_t m1, uintptr_t m2, uintptr_t m3,
             uintptr_t *out_buf)
{
    object_header_t *ep_obj =
        endpoint_object_from_fd(fd, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE);
    sched_task_t *self = sched_get_current();
    int rc;

    if (!ep_obj || !self || !out_buf)
    {
        object_dereference(ep_obj);
        return -1;
    }

    if (!paging_user_range_ok((uintptr_t)out_buf, sizeof(uintptr_t) * 4, true))
    {
        object_dereference(ep_obj);
        return -1;
    }

    rc = ipc_call_words(ep_obj, m0, m1, m2, m3);
    object_dereference(ep_obj);
    if (rc < 0)
        return -1;

    /* reply() stored the reply words in our ipc_msg. */
    if (copy_to_user(out_buf, self->ipc_msg, sizeof(self->ipc_msg)) < 0)
        return -1;
    return 0;
}

int ipc_kernel_call(object_header_t *ep_obj, const uintptr_t msg[4],
                    uintptr_t out[4])
{
    sched_task_t *self = sched_get_current();

    if (!self || !msg || !out)
        return -1;

    if (ipc_call_words(ep_obj, msg[0], msg[1], msg[2], msg[3]) < 0)
        return -1;

    for (int i = 0; i < 4; i++)
        out[i] = self->ipc_msg[i];

    return 0;
}

int ipc_reply(uintptr_t m0, uintptr_t m1, uintptr_t m2, uintptr_t m3)
{
    sched_task_t *self = sched_get_current();
    sched_task_t *caller;
    uint32_t caller_tid;
    object_header_t *ep_obj;
    endpoint_body_t *ep;
    uintptr_t words[4] = { m0, m1, m2, m3 };
    uint32_t flags;
    int rc;

    if (!self || !self->ipc_reply_to || !self->ipc_reply_object)
        return -1;

    caller = self->ipc_reply_to;
    caller_tid = self->ipc_reply_tid;
    ep_obj = self->ipc_reply_object;
    ep = object_body(ep_obj);

    self->ipc_reply_to = NULL;
    self->ipc_reply_tid = 0;
    self->ipc_reply_object = NULL;

    /*
     * Never dereference @caller before verifying it is still waiting on
     * ep->reply_waiters: a killed caller may already have been reaped and
     * freed.  sched_wq_reply_wake() performs the liveness check, message
     * copy and wake atomically under sched_state_lock.
     */
    spin_lock_irqsave(&ep->lock, &flags);
    rc = sched_wq_reply_wake(&ep->reply_waiters, caller, caller_tid, words, 0);
    spin_unlock_irqrestore(&ep->lock, flags);

    object_dereference(ep_obj);
    return rc == 0 ? 0 : -1;
}

void ipc_abort_reply_parts(struct sched_task *caller, uint32_t caller_tid,
                           struct object_header *ep_obj)
{
    endpoint_body_t *ep;
    uint32_t flags;

    if (caller && ep_obj)
    {
        ep = object_body(ep_obj);
        if (ep)
        {
            spin_lock_irqsave(&ep->lock, &flags);
            sched_wq_reply_wake(&ep->reply_waiters, caller, caller_tid,
                                NULL, -1);
            spin_unlock_irqrestore(&ep->lock, flags);
        }
    }

    if (ep_obj)
        object_dereference(ep_obj);
}

void ipc_abort_pending_reply(struct sched_task *t)
{
    sched_task_t *caller;
    uint32_t caller_tid;
    object_header_t *ep_obj;

    if (!t)
        return;

    caller = t->ipc_reply_to;
    caller_tid = t->ipc_reply_tid;
    ep_obj = t->ipc_reply_object;

    t->ipc_reply_to = NULL;
    t->ipc_reply_tid = 0;
    t->ipc_reply_object = NULL;

    ipc_abort_reply_parts(caller, caller_tid, ep_obj);
}

/* ------------------------------------------------------------------ */
/* Endpoints as file descriptors (read/write)                          */
/* ------------------------------------------------------------------ */

/*
 * One message is four machine words: word0 carries the payload length and
 * words1..3 carry the payload.  The layout is the ABI documented in
 * kernel/ipc.h and shared with user-space servers.
 *
 * Payload bytes are copied word by word through a uint8_t view so the
 * same code works for 32- and 64-bit words.
 */

int ipc_endpoint_read(int fd, void *buf, size_t len, size_t *done)
{
    uintptr_t msg[4];
    uintptr_t nbytes;
    int cap = -1;

    if (done)
        *done = 0;
    if (!buf || !done)
        return -EINVAL;

    if (ipc_recv_words(fd, msg, &cap) < 0)
        return -EIO;

    /*
     * read(2) has no capability output.  A message that carried one
     * would leak its descriptor, so close it; the console protocol never
     * transfers capabilities.
     */
    if (cap >= 0)
        fd_close(cap);

    nbytes = msg[0];
    if (nbytes > (uintptr_t)len ||
        nbytes > (uintptr_t)IPC_MSG_PAYLOAD_MAX)
        return -EINVAL; /* no truncation: the message is consumed and lost */

    /* @buf is a kernel bounce buffer provided by sys_readfd(). */
    memcpy(buf, (const uint8_t *)&msg[1], (size_t)nbytes);
    *done = (size_t)nbytes;
    return 0;
}

int ipc_endpoint_write(int fd, const void *buf, size_t len, size_t *done)
{
    const uint8_t *src = (const uint8_t *)buf;
    size_t total = 0;

    if (done)
        *done = 0;
    if (!buf || !done)
        return -EINVAL;

    while (total < len)
    {
        uintptr_t msg[4] = { 0, 0, 0, 0 };
        size_t chunk = len - total;

        if (chunk > IPC_MSG_PAYLOAD_MAX)
            chunk = IPC_MSG_PAYLOAD_MAX;

        msg[0] = (uintptr_t)chunk;
        /* @src is a kernel bounce buffer provided by sys_writefd(). */
        memcpy(&msg[1], src + total, chunk);

        /* Synchronous send: blocks until a receiver takes this chunk. */
        if (ipc_send(fd, msg[0], msg[1], msg[2], msg[3],
                     (uintptr_t)-1) < 0)
        {
            *done = total;
            /* A partial write reports what was delivered; nothing is EIO. */
            return total > 0 ? 0 : -EIO;
        }
        total += chunk;
    }

    *done = total;
    return 0;
}
