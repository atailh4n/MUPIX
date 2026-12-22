// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/ipc.h>

#include <cred.h>
#include <kernel/errno.h>
#include <kernel/fd.h>
#include <kernel/object.h>
#include <kernel/sched.h>
#include <kernel/syscall.h>
#include <kernel/task.h>
#include <kernel/time.h>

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

typedef enum ipc_wait_state
{
    IPC_WAIT_QUEUED_SEND = 0,
    IPC_WAIT_QUEUED_RECV = 1,
    IPC_WAIT_DELIVERING  = 2,
    IPC_WAIT_AWAIT_REPLY = 3,
    IPC_WAIT_DONE        = 4
} ipc_wait_state_t;

typedef struct ipc_wait
{
    struct ipc_wait *prev;
    struct ipc_wait *next;
    sched_task_t *task;
    uint64_t token;
    ipc_wait_state_t state;
    uint8_t is_call;
    uint64_t peer;
    int result;
    uint32_t proto;
    uint64_t words[4];
    object_header_t *cap_obj;
    uint32_t cap_rights;
    int32_t installed_fd;
    cred_t *sender_cred; /* immutable sender snapshot, owned until handed off */
} ipc_wait_t;

typedef struct ipc_wait_list
{
    ipc_wait_t *head;
    ipc_wait_t *tail;
} ipc_wait_list_t;

#define IPC_WAIT_LIST_INIT { NULL, NULL }

static void wait_list_push_tail(ipc_wait_list_t *list, ipc_wait_t *node)
{
    node->prev = list->tail;
    node->next = NULL;
    if (list->tail)
        list->tail->next = node;
    else
        list->head = node;
    list->tail = node;
}

static void wait_list_push_head(ipc_wait_list_t *list, ipc_wait_t *node)
{
    node->prev = NULL;
    node->next = list->head;
    if (list->head)
        list->head->prev = node;
    else
        list->tail = node;
    list->head = node;
}

static ipc_wait_t *wait_list_pop_head(ipc_wait_list_t *list)
{
    ipc_wait_t *node = list->head;

    if (!node)
        return NULL;
    list->head = node->next;
    if (list->head)
        list->head->prev = NULL;
    else
        list->tail = NULL;
    node->prev = NULL;
    node->next = NULL;
    return node;
}

static void wait_list_remove(ipc_wait_list_t *list, ipc_wait_t *node)
{
    if (node->prev)
        node->prev->next = node->next;
    else if (list->head == node)
        list->head = node->next;

    if (node->next)
        node->next->prev = node->prev;
    else if (list->tail == node)
        list->tail = node->prev;

    node->prev = NULL;
    node->next = NULL;
}

typedef struct endpoint_body
{
    spinlock_t lock;
    wait_queue_t senders;
    wait_queue_t receivers;
    wait_queue_t reply_waiters; /* v1 callers waiting for our reply */

    /* IPC v2 queues and server-death lifecycle */
    wait_queue_t v2_sleepq;
    ipc_wait_list_t v2_senders;
    ipc_wait_list_t v2_receivers;
    ipc_wait_list_t v2_reply_waiters;
    uint64_t next_token;
    uint32_t recv_handles;
    uint8_t dead;

    /*
     * ENDPOINT_LIST identity (task 02 §3.4): a monotonic id, the creating
     * process and the global table link.  @self points back at the object
     * header so mode/type can be read while the object is alive; @id == 0
     * means "not in the table".
     */
    uint32_t endpoint_id;
    uint32_t owner_pid;
    object_header_t *self;
    struct endpoint_body *global_next;
} endpoint_body_t;

/*
 * Global endpoint table for ENDPOINT_LIST.  @endpoint_list_lock protects
 * the list, the id counter and the identity fields; objects are removed in
 * endpoint_destroy() before their memory is freed, so an entry reached
 * under the lock is alive.
 */
static spinlock_t endpoint_list_lock;
static endpoint_body_t *endpoint_list;
static uint32_t next_endpoint_id = 1;

static void endpoint_destroy(object_header_t *object);
static void endpoint_handle_add(object_header_t *object, uint32_t granted);
static void endpoint_handle_remove(object_header_t *object, uint32_t granted);

static object_type_t endpoint_type_desc = {
    .name = "endpoint",
    .parse = NULL, /* an endpoint cannot contain a path */
    .destroy = endpoint_destroy,
    .handle_add = endpoint_handle_add,
    .handle_remove = endpoint_handle_remove,
};

object_type_t *endpoint_object_type(void)
{
    return &endpoint_type_desc;
}

/*
 * Mark @ep dead and wake every blocked v1 and v2 waiter.  Caller holds
 * @ep->lock.  Any pinned capability refs on v2 waiters remain attached to
 * their wait records so the woken threads release them outside @ep->lock.
 */
static void endpoint_wake_dead_locked(endpoint_body_t *ep)
{
    sched_task_t *t;
    ipc_wait_t *w;

    ep->dead = 1;

    while ((w = wait_list_pop_head(&ep->v2_senders)) != NULL)
    {
        w->state = IPC_WAIT_DONE;
        w->result = -EPIPE;
        sched_wq_remove_wake(&ep->v2_sleepq, w->task, -EPIPE);
    }
    while ((w = wait_list_pop_head(&ep->v2_receivers)) != NULL)
    {
        w->state = IPC_WAIT_DONE;
        w->result = -EPIPE;
        sched_wq_remove_wake(&ep->v2_sleepq, w->task, -EPIPE);
    }
    while ((w = wait_list_pop_head(&ep->v2_reply_waiters)) != NULL)
    {
        w->state = IPC_WAIT_DONE;
        w->result = -EPIPE;
        sched_wq_remove_wake(&ep->v2_sleepq, w->task, -EPIPE);
    }

    while ((t = sched_wq_pop(&ep->senders)) != NULL)
        sched_wake(t, -1);
    while ((t = sched_wq_pop(&ep->receivers)) != NULL)
        sched_wake(t, -1);
    while ((t = sched_wq_pop(&ep->reply_waiters)) != NULL)
        sched_wake(t, -1);
}

static void endpoint_mark_dead(endpoint_body_t *ep)
{
    uint32_t flags;

    if (!ep)
        return;

    spin_lock_irqsave(&ep->lock, &flags);
    endpoint_wake_dead_locked(ep);
    spin_unlock_irqrestore(&ep->lock, flags);
}

/*
 * Lock-free handle accounting: legacy v1 ipc_send() calls
 * fd_capability_transfer() under ep->lock, so handle_add MUST NOT acquire
 * ep->lock.  handle_remove runs outside fd_lock (object_close_finish /
 * object_handle_table_destroy).
 */
static void endpoint_handle_add(object_header_t *object, uint32_t granted)
{
    endpoint_body_t *ep = object_body(object);

    if (ep && (granted & OBJECT_ACCESS_IPC_RECV))
        __atomic_add_fetch(&ep->recv_handles, 1, __ATOMIC_ACQ_REL);
}

static void endpoint_handle_remove(object_header_t *object, uint32_t granted)
{
    endpoint_body_t *ep = object_body(object);

    if (!ep || !(granted & OBJECT_ACCESS_IPC_RECV))
        return;

    if (__atomic_sub_fetch(&ep->recv_handles, 1, __ATOMIC_ACQ_REL) == 0)
        endpoint_mark_dead(ep);
}

/*
 * Wake every blocked peer with an error so nobody blocks forever on a
 * dead endpoint.  Called at ref_count == 0 (last handle closed or the
 * owning handle table destroyed).
 */
static void endpoint_destroy(object_header_t *object)
{
    endpoint_body_t *ep = object_body(object);

    if (ep)
    {
        uint32_t flags;

        /* Unlink from the ENDPOINT_LIST table while the object is alive. */
        spin_lock_irqsave(&endpoint_list_lock, &flags);
        if (ep->endpoint_id != 0)
        {
            endpoint_body_t **pp = &endpoint_list;

            while (*pp && *pp != ep)
                pp = &(*pp)->global_next;
            if (*pp == ep)
                *pp = ep->global_next;
            ep->global_next = NULL;
            ep->endpoint_id = 0;
        }
        spin_unlock_irqrestore(&endpoint_list_lock, flags);
    }
    endpoint_mark_dead(ep);
}

int ipc_endpoint_enumerate(uint32_t index, ipc_endpoint_info_t *out,
                           uint32_t *total)
{
    endpoint_body_t *found = NULL;
    uint32_t seen = 0;
    uint32_t flags;

    if (!total)
        return -EINVAL;

    spin_lock_irqsave(&endpoint_list_lock, &flags);
    for (endpoint_body_t *ep = endpoint_list; ep; ep = ep->global_next)
    {
        if (seen == index && !found)
            found = ep;
        seen++;
    }
    *total = seen;
    if (!out)
    {
        spin_unlock_irqrestore(&endpoint_list_lock, flags);
        return 0;
    }
    if (!found)
    {
        spin_unlock_irqrestore(&endpoint_list_lock, flags);
        return -ENOENT;
    }

    out->endpoint_id = found->endpoint_id;
    out->owner_pid = found->owner_pid;
    out->mode = found->self ? found->self->security.mode : 0;
    out->type[0] = '\0';
    if (found->self && found->self->type && found->self->type->name)
    {
        size_t n = 0;

        while (n + 1 < sizeof(out->type) && found->self->type->name[n])
        {
            out->type[n] = found->self->type->name[n];
            n++;
        }
        out->type[n] = '\0';
    }
    spin_unlock_irqrestore(&endpoint_list_lock, flags);
    return 0;
}

/* Test the endpoint without sending a probe or consuming a message. */
int ipc_endpoint_status(object_header_t *obj)
{
    if (!obj || obj->type != &endpoint_type_desc)
        return -EINVAL;
    endpoint_body_t *ep = object_body(obj);
    uint32_t flags;
    spin_lock_irqsave(&ep->lock, &flags);
    const int rc = ep->dead ? -EPIPE : 0;
    spin_unlock_irqrestore(&ep->lock, flags);
    return rc;
}

int ipc_endpoint_create(uint32_t mode)
{
    task_t *current = task_get_current();
    object_security_t security;
    cred_t *cred;
    object_header_t *object;
    endpoint_body_t *ep;
    int fd;

    if (!current)
        return -1;

    cred = cred_current_get();
    if (!cred)
        return -1;

    /*
     * The endpoint is owned by the creating credential.  @mode is the
     * permission for everybody else: 0 (the legacy default) means the
     * owner-only 0600, anything else is the caller's 07777 bits.
     */
    object_security_init(&security, cred->euid, cred->egid,
                         mode ? (uint16_t)(mode & 07777u) : 0600u);
    cred_put(cred);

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
    ep->v2_sleepq = (wait_queue_t)WAIT_QUEUE_INIT;
    ep->v2_senders = (ipc_wait_list_t)IPC_WAIT_LIST_INIT;
    ep->v2_receivers = (ipc_wait_list_t)IPC_WAIT_LIST_INIT;
    ep->v2_reply_waiters = (ipc_wait_list_t)IPC_WAIT_LIST_INIT;
    ep->next_token = 0;
    ep->recv_handles = 0;
    ep->dead = 0;

    /* Publish the endpoint identity for ENDPOINT_LIST. */
    {
        uint32_t flags;

        ep->self = object;
        ep->owner_pid = (current->proc) ? current->proc->pid : 0;
        spin_lock_irqsave(&endpoint_list_lock, &flags);
        ep->endpoint_id = next_endpoint_id++;
        ep->global_next = endpoint_list;
        endpoint_list = ep;
        spin_unlock_irqrestore(&endpoint_list_lock, flags);
    }

    fd = fd_install_object(object, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE |
                                       OBJECT_ACCESS_IPC_CALL |
                                       OBJECT_ACCESS_IPC_SEND |
                                       OBJECT_ACCESS_IPC_RECV |
                                       OBJECT_ACCESS_TRANSFER);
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

static int ipc_send_obj(object_header_t *ep_obj, uintptr_t m0, uintptr_t m1,
                        uintptr_t m2, uintptr_t m3, uintptr_t cap)
{
    endpoint_body_t *ep = (ep_obj && ep_obj->type == &endpoint_type_desc)
                              ? object_body(ep_obj)
                              : NULL;
    sched_task_t *self = sched_get_current();
    sched_task_t *receiver;
    uint32_t flags;
    int cap_handle;
    int status;

    if (!ep || !self)
        return -1;

    /* Reject 64-bit values that would silently truncate into a valid fd. */
    if (cap != (uintptr_t)-1 && cap > 0x7FFFFFFFu)
        return -1;

    spin_lock_irqsave(&ep->lock, &flags);

    if (ep->dead)
    {
        spin_unlock_irqrestore(&ep->lock, flags);
        return -1;
    }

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
    return status;
}

int ipc_send(int fd, uintptr_t m0, uintptr_t m1, uintptr_t m2, uintptr_t m3,
             uintptr_t cap)
{
    object_header_t *ep_obj = endpoint_object_from_fd(fd, OBJECT_ACCESS_WRITE);
    if (!ep_obj)
        return -1;
    const int rc = ipc_send_obj(ep_obj, m0, m1, m2, m3, cap);
    object_dereference(ep_obj);
    return rc;
}

/*
 * Receive one message into KERNEL memory: @msg is a four-word buffer and
 * @cap_out a kernel int, neither validated against a user address space.
 * Caller holds a reference on @ep_obj.
 */
static int ipc_recv_words_obj(object_header_t *ep_obj, uintptr_t msg[4],
                              int *cap_out)
{
    sched_task_t *self = sched_get_current();
    endpoint_body_t *ep;
    sched_task_t *sender;
    uint32_t flags;
    int status;
    int cap_handle;

    if (!self || !msg || !cap_out || !ep_obj ||
        ep_obj->type != &endpoint_type_desc)
        return -1;

    /*
     * We owe a reply: taking another message could strand the caller we
     * already have.  Refuse until reply() clears ipc_reply_to.
     */
    if (self->ipc_reply_to || self->ipc_reply_token != 0)
        return -1;

    ep = object_body(ep_obj);
    if (!ep)
        return -1;

    spin_lock_irqsave(&ep->lock, &flags);

    if (ep->dead)
    {
        spin_unlock_irqrestore(&ep->lock, flags);
        return -1;
    }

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

    if (status < 0)
        return -1;

    for (int i = 0; i < 4; i++)
        msg[i] = self->ipc_msg[i];
    *cap_out = self->ipc_cap_handle;
    return 0;
}

static int ipc_recv_words(int fd, uintptr_t msg[4], int *cap_out)
{
    object_header_t *ep_obj = endpoint_object_from_fd(fd, OBJECT_ACCESS_READ);
    if (!ep_obj)
        return -1;
    const int rc = ipc_recv_words_obj(ep_obj, msg, cap_out);
    object_dereference(ep_obj);
    return rc;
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
static int ipc_call_words_timeout(object_header_t *ep_obj, uintptr_t m0,
                                  uintptr_t m1, uintptr_t m2, uintptr_t m3,
                                  uintptr_t cap, uint32_t timeout_ticks)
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

    if (ep->dead)
    {
        spin_unlock_irqrestore(&ep->lock, flags);
        return -1;
    }

    receiver = sched_wq_pop(&ep->receivers);
    if (receiver)
    {
        int cap_handle = -1;

        if (cap != (uintptr_t)-1 &&
            fd_capability_transfer(self, (int)cap, receiver, &cap_handle) < 0)
        {
            sched_wq_append(&ep->receivers, receiver);
            spin_unlock_irqrestore(&ep->lock, flags);
            return -1;
        }

        receiver->ipc_msg[0] = m0;
        receiver->ipc_msg[1] = m1;
        receiver->ipc_msg[2] = m2;
        receiver->ipc_msg[3] = m3;
        receiver->ipc_cap_handle = cap_handle;
        receiver->ipc_call = 0;
        receiver->ipc_reply_to = self;
        receiver->ipc_reply_tid = self->pid;
        receiver->ipc_reply_object = ep_obj;
        object_reference(ep_obj);
        sched_wake(receiver, 0);

        if (timeout_ticks)
            sched_block_timeout(&ep->reply_waiters, timeout_ticks);
        else
            sched_block_prepare(&ep->reply_waiters);
        spin_unlock_irqrestore(&ep->lock, flags);
    }
    else
    {
        self->ipc_msg[0] = m0;
        self->ipc_msg[1] = m1;
        self->ipc_msg[2] = m2;
        self->ipc_msg[3] = m3;
        self->ipc_cap = cap;
        self->ipc_call = 1;

        if (timeout_ticks)
            sched_block_timeout(&ep->senders, timeout_ticks);
        else
            sched_block_prepare(&ep->senders);
        spin_unlock_irqrestore(&ep->lock, flags);
    }

    return sched_block_finish();
}

static int ipc_call_words(object_header_t *ep_obj, uintptr_t m0, uintptr_t m1,
                          uintptr_t m2, uintptr_t m3, uintptr_t cap)
{
    return ipc_call_words_timeout(ep_obj, m0, m1, m2, m3, cap, 0);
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

    rc = ipc_call_words(ep_obj, m0, m1, m2, m3, (uintptr_t)-1);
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

    if (ipc_call_words(ep_obj, msg[0], msg[1], msg[2], msg[3], (uintptr_t)-1) < 0)
        return -1;

    for (int i = 0; i < 4; i++)
        out[i] = self->ipc_msg[i];

    return 0;
}

int ipc_kernel_call_cap(object_header_t *ep_obj, const uintptr_t msg[4],
                        uintptr_t cap, uintptr_t out[4])
{
    sched_task_t *self = sched_get_current();

    if (!self || !msg || !out)
        return -1;
    if (cap != (uintptr_t)-1 && cap > 0x7FFFFFFFu)
        return -1;

    if (ipc_call_words(ep_obj, msg[0], msg[1], msg[2], msg[3], cap) < 0)
        return -1;

    for (int i = 0; i < 4; i++)
        out[i] = self->ipc_msg[i];

    return 0;
}

int ipc_kernel_call_cap_timeout(object_header_t *ep_obj,
                                const uintptr_t msg[4], uintptr_t cap,
                                uint32_t timeout_ticks, uintptr_t out[4])
{
    sched_task_t *self = sched_get_current();

    if (!self || !msg || !out)
        return -1;
    if (cap != (uintptr_t)-1 && cap > 0x7FFFFFFFu)
        return -1;

    if (ipc_call_words_timeout(ep_obj, msg[0], msg[1], msg[2], msg[3], cap,
                               timeout_ticks) < 0)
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

void ipc_abort_reply_v2_parts(struct object_header *ep_obj, uint64_t token)
{
    endpoint_body_t *ep;
    uint32_t flags;

    if (ep_obj && token != 0)
    {
        ep = object_body(ep_obj);
        if (ep)
        {
            spin_lock_irqsave(&ep->lock, &flags);
            for (ipc_wait_t *w = ep->v2_reply_waiters.head; w; w = w->next)
            {
                if (w->token == token)
                {
                    wait_list_remove(&ep->v2_reply_waiters, w);
                    w->state = IPC_WAIT_DONE;
                    w->result = -EPIPE;
                    sched_wq_remove_wake(&ep->v2_sleepq, w->task, -EPIPE);
                    break;
                }
            }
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
    uint64_t reply_token;
    object_header_t *ep_obj;

    if (!t)
        return;

    caller = t->ipc_reply_to;
    caller_tid = t->ipc_reply_tid;
    reply_token = t->ipc_reply_token;
    ep_obj = t->ipc_reply_object;

    t->ipc_reply_to = NULL;
    t->ipc_reply_tid = 0;
    t->ipc_reply_token = 0;
    t->ipc_reply_object = NULL;

    if (reply_token != 0)
        ipc_abort_reply_v2_parts(ep_obj, reply_token);
    else
        ipc_abort_reply_parts(caller, caller_tid, ep_obj);
}

/* ------------------------------------------------------------------ */
/* IPC v2 (MUPIX 0.7-A)                                                */
/* ------------------------------------------------------------------ */

static void ipc_cap_inflight_acquire(object_header_t *obj, uint32_t rights)
{
    if (obj && obj->type == &endpoint_type_desc &&
        (rights & OBJECT_ACCESS_IPC_RECV))
    {
        endpoint_body_t *ep = object_body(obj);
        if (ep)
            __atomic_add_fetch(&ep->recv_handles, 1, __ATOMIC_ACQ_REL);
    }
}

static void ipc_cap_inflight_release(object_header_t *obj, uint32_t rights)
{
    if (obj && obj->type == &endpoint_type_desc &&
        (rights & OBJECT_ACCESS_IPC_RECV))
    {
        endpoint_body_t *ep = object_body(obj);
        if (ep &&
            __atomic_sub_fetch(&ep->recv_handles, 1, __ATOMIC_ACQ_REL) == 0)
            endpoint_mark_dead(ep);
    }
}

static void ipc_cap_drop_inflight(object_header_t *obj, uint32_t rights)
{
    if (!obj)
        return;
    ipc_cap_inflight_release(obj, rights);
    object_dereference(obj);
}

static int ipc_v2_validate_header(const mupix_ipc_msg_t *msg)
{
    if (!msg)
        return -EINVAL;
    if (msg->size != sizeof(mupix_ipc_msg_t))
        return -EINVAL;
    if (msg->version != MUPIX_IPC_V2_VERSION)
        return -EINVAL;
    if ((msg->flags & ~MUPIX_IPC_FLAG_VALID_MASK) != 0)
        return -EINVAL;
    return 0;
}

static int ipc_v2_deadline_to_ticks(uint32_t flags, uint64_t deadline_ns,
                                    int *has_timeout, uint32_t *ticks_out)
{
    *has_timeout = 0;
    *ticks_out = 0;

    if (deadline_ns == 0)
    {
        if (flags & MUPIX_IPC_FLAG_ABSTIME)
            return -ETIMEDOUT;
        return 0;
    }

    uint64_t delta_ns = deadline_ns;
    if (flags & MUPIX_IPC_FLAG_ABSTIME)
    {
        const uint64_t now = time_monotonic_ns();
        if (deadline_ns <= now)
            return -ETIMEDOUT;
        delta_ns = deadline_ns - now;
    }

    mupix_timespec_t ts;
    uint64_t ticks = 0;

    time_ns_to_timespec(delta_ns, &ts);
    if (time_timespec_to_ticks(ts.sec, ts.nsec, &ticks) != 0)
        return -EINVAL;
    if (ticks == 0)
        ticks = 1;

    *has_timeout = 1;
    *ticks_out = (uint32_t)ticks;
    return 0;
}

static int ipc_v2_endpoint_from_fd(int fd, uint32_t access,
                                   object_header_t **out_obj)
{
    object_header_t *obj = NULL;
    int rc = fd_get_object_err(fd, access, &obj);

    if (rc < 0)
        return rc;
    if (obj->type != &endpoint_type_desc)
    {
        object_dereference(obj);
        return -EINVAL;
    }
    *out_obj = obj;
    return 0;
}

/*
 * Finalize a stack-allocated wait record @w after returning from
 * sched_block_finish().  Waits out any concurrent IPC_WAIT_DELIVERING handoff
 * so @w and @w->task stay valid until the peer drops its pointer, then runs
 * the single-winner transition under @ep->lock.
 */
static int ipc_v2_wait_resolve(endpoint_body_t *ep, ipc_wait_t *w,
                               int wake_status)
{
    object_header_t *leftover_cap = NULL;
    uint32_t leftover_rights = 0;
    cred_t *leftover_cred = NULL;
    uint32_t flags;
    int final_rc;

    spin_lock_irqsave(&ep->lock, &flags);
    while (w->state == IPC_WAIT_DELIVERING)
    {
        spin_unlock_irqrestore(&ep->lock, flags);
        sched_schedule();
        spin_lock_irqsave(&ep->lock, &flags);
    }

    if (w->state == IPC_WAIT_DONE)
    {
        /*
         * A delivered message keeps its sender snapshot in @w: the
         * receiver publishes it (ipc_peer_cred) and the sender path drops
         * the (normally already transferred) reference itself.
         */
        final_rc = w->result;
        leftover_cap = w->cap_obj;
        leftover_rights = w->cap_rights;
        w->cap_obj = NULL;
    }
    else
    {
        if (w->state == IPC_WAIT_QUEUED_SEND)
            wait_list_remove(&ep->v2_senders, w);
        else if (w->state == IPC_WAIT_QUEUED_RECV)
            wait_list_remove(&ep->v2_receivers, w);
        else if (w->state == IPC_WAIT_AWAIT_REPLY)
            wait_list_remove(&ep->v2_reply_waiters, w);

        leftover_cap = w->cap_obj;
        leftover_rights = w->cap_rights;
        w->cap_obj = NULL;
        /* An undelivered message still owns its sender snapshot. */
        leftover_cred = w->sender_cred;
        w->sender_cred = NULL;
        w->state = IPC_WAIT_DONE;
        final_rc = (wake_status < 0) ? wake_status : -EINTR;
        w->result = final_rc;
    }
    spin_unlock_irqrestore(&ep->lock, flags);

    sched_ipc_block_clear();

    if (leftover_cap)
        ipc_cap_drop_inflight(leftover_cap, leftover_rights);
    cred_put(leftover_cred);

    return final_rc;
}

static uint64_t endpoint_alloc_token_locked(endpoint_body_t *ep)
{
    ep->next_token++;
    if (ep->next_token == 0)
        ep->next_token = 1;
    return ep->next_token;
}

static int ipc_send_or_call_v2(int ep_fd, mupix_ipc_msg_t *user_msg,
                               int is_call)
{
    sched_task_t *self = sched_get_current();
    mupix_ipc_msg_t req;
    object_header_t *ep_obj = NULL;
    endpoint_body_t *ep;
    object_header_t *cap_obj = NULL;
    uint32_t cap_rights = 0;
    int has_timeout = 0;
    uint32_t timeout_ticks = 0;
    uint32_t flags;
    int rc;

    if (!self || !user_msg)
        return -EFAULT;

    if (is_call &&
        !paging_user_range_ok((uintptr_t)user_msg, sizeof(req), true))
        return -EFAULT;

    if (copy_from_user(&req, user_msg, sizeof(req)) < 0)
        return -EFAULT;

    rc = ipc_v2_validate_header(&req);
    if (rc < 0)
        return rc;

    if (!self->proc)
        return -ESRCH;
    if (req.flags & MUPIX_IPC_FLAG_PEER)
        return -EINVAL;

    if (is_call && (req.flags & MUPIX_IPC_FLAG_NONBLOCK))
        return -EINVAL;

    rc = ipc_v2_endpoint_from_fd(
        ep_fd, is_call ? OBJECT_ACCESS_IPC_CALL : OBJECT_ACCESS_IPC_SEND,
        &ep_obj);
    if (rc < 0)
        return rc;

    ep = object_body(ep_obj);
    if (!ep)
    {
        object_dereference(ep_obj);
        return -EINVAL;
    }

    if ((req.flags & MUPIX_IPC_FLAG_NONBLOCK) == 0)
    {
        rc = ipc_v2_deadline_to_ticks(req.flags, req.deadline_ns,
                                      &has_timeout, &timeout_ticks);
        if (rc < 0)
        {
            object_dereference(ep_obj);
            return rc;
        }
    }

    /*
     * Pin the transferred capability object BEFORE queueing so closing or
     * reusing the sender's numeric fd while blocked never alters the object.
     */
    if (req.cap_fd != -1)
    {
        rc = fd_resolve_for_transfer(self, req.cap_fd, req.cap_rights,
                                     &cap_obj, &cap_rights);
        if (rc < 0)
        {
            object_dereference(ep_obj);
            return rc;
        }
        ipc_cap_inflight_acquire(cap_obj, cap_rights);
    }

    /*
     * Snapshot the sender credential once, before either rendezvous path
     * can block.  The message owns this reference until the receiver
     * consumes it; the (euid << 32) | pid word stays as a cheap hint.
     */
    cred_t *sender_cred = cred_current_get();
    if (!sender_cred)
    {
        ipc_cap_drop_inflight(cap_obj, cap_rights);
        object_dereference(ep_obj);
        return -ESRCH;
    }
    const uint64_t peer =
        ((uint64_t)sender_cred->euid << 32) | (uint32_t)self->proc->pid;

    ipc_wait_t w;
    memset(&w, 0, sizeof(w));
    w.task = self;
    w.is_call = (uint8_t)(is_call ? 1 : 0);
    w.installed_fd = -1;

    spin_lock_irqsave(&ep->lock, &flags);

    if (ep->dead)
    {
        spin_unlock_irqrestore(&ep->lock, flags);
        cred_put(sender_cred);
        ipc_cap_drop_inflight(cap_obj, cap_rights);
        object_dereference(ep_obj);
        return -EPIPE;
    }

    if (self->exit_requested)
    {
        spin_unlock_irqrestore(&ep->lock, flags);
        cred_put(sender_cred);
        ipc_cap_drop_inflight(cap_obj, cap_rights);
        object_dereference(ep_obj);
        return -EINTR;
    }

    ipc_wait_t *rcv_w = wait_list_pop_head(&ep->v2_receivers);
    if (rcv_w)
    {
        /*
         * Direct handoff to a waiting receiver.  Mark DELIVERING so @rcv_w
         * stays alive while we install the capability fd outside ep->lock.
         */
        sched_task_t *rcv_task = rcv_w->task;
        int new_fd = -1;

        rcv_w->state = IPC_WAIT_DELIVERING;
        spin_unlock_irqrestore(&ep->lock, flags);

        if (cap_obj)
        {
            new_fd = fd_install_object_for_task(rcv_task, cap_obj, cap_rights);
            ipc_cap_inflight_release(cap_obj, cap_rights);
            if (new_fd < 0)
            {
                object_dereference(cap_obj);
                spin_lock_irqsave(&ep->lock, &flags);
                rcv_w->installed_fd = -1;
                rcv_w->result = ep->dead ? -EPIPE : new_fd;
                rcv_w->state = IPC_WAIT_DONE;
                sched_wq_remove_wake(&ep->v2_sleepq, rcv_task, rcv_w->result);
                rc = rcv_w->result;
                spin_unlock_irqrestore(&ep->lock, flags);
                cred_put(sender_cred);
                object_dereference(ep_obj);
                return rc;
            }
            /* fd_install_object_for_task consumed our reference to cap_obj. */
            cap_obj = NULL;
        }

        spin_lock_irqsave(&ep->lock, &flags);

        if (ep->dead)
        {
            spin_unlock_irqrestore(&ep->lock, flags);
            if (new_fd >= 0)
                fd_close_for_task(rcv_task, new_fd);
            spin_lock_irqsave(&ep->lock, &flags);
            rcv_w->installed_fd = -1;
            rcv_w->result = -EPIPE;
            rcv_w->state = IPC_WAIT_DONE;
            sched_wq_remove_wake(&ep->v2_sleepq, rcv_task, -EPIPE);
            spin_unlock_irqrestore(&ep->lock, flags);
            cred_put(sender_cred);
            object_dereference(ep_obj);
            return -EPIPE;
        }

        if (is_call)
        {
            const uint64_t tok = endpoint_alloc_token_locked(ep);
            w.token = tok;
            w.state = IPC_WAIT_AWAIT_REPLY;

            const int prep_rc = sched_ipc_block_prepare(
                &ep->v2_sleepq, &w, has_timeout, timeout_ticks);
            if (prep_rc < 0)
            {
                spin_unlock_irqrestore(&ep->lock, flags);
                if (new_fd >= 0)
                    fd_close_for_task(rcv_task, new_fd);
                spin_lock_irqsave(&ep->lock, &flags);
                if (ep->dead)
                {
                    rcv_w->installed_fd = -1;
                    rcv_w->result = -EPIPE;
                    rcv_w->state = IPC_WAIT_DONE;
                    sched_wq_remove_wake(&ep->v2_sleepq, rcv_task, -EPIPE);
                }
                else
                {
                    rcv_w->state = IPC_WAIT_QUEUED_RECV;
                    wait_list_push_head(&ep->v2_receivers, rcv_w);
                }
                spin_unlock_irqrestore(&ep->lock, flags);
                cred_put(sender_cred);
                object_dereference(ep_obj);
                return prep_rc;
            }

            wait_list_push_tail(&ep->v2_reply_waiters, &w);
            rcv_task->ipc_reply_token = tok;
            rcv_task->ipc_reply_object = ep_obj;
            object_reference(ep_obj);
        }

        rcv_w->peer = peer;
        rcv_w->sender_cred = sender_cred;
        sender_cred = NULL;
        rcv_w->proto = req.proto;
        for (int i = 0; i < 4; i++)
            rcv_w->words[i] = req.words[i];
        rcv_w->installed_fd = new_fd;
        rcv_w->cap_rights = (new_fd >= 0) ? cap_rights : 0;
        rcv_w->result = 0;
        rcv_w->state = IPC_WAIT_DONE;
        sched_wq_remove_wake(&ep->v2_sleepq, rcv_task, 0);

        spin_unlock_irqrestore(&ep->lock, flags);

        if (!is_call)
        {
            object_dereference(ep_obj);
            return 0;
        }
    }
    else
    {
        if (req.flags & MUPIX_IPC_FLAG_NONBLOCK)
        {
            spin_unlock_irqrestore(&ep->lock, flags);
            cred_put(sender_cred);
            ipc_cap_drop_inflight(cap_obj, cap_rights);
            object_dereference(ep_obj);
            return -EAGAIN;
        }

        w.peer = peer;
        w.state = IPC_WAIT_QUEUED_SEND;
        w.proto = req.proto;
        for (int i = 0; i < 4; i++)
            w.words[i] = req.words[i];
        w.cap_obj = cap_obj;
        w.cap_rights = cap_rights;

        const int prep_rc = sched_ipc_block_prepare(&ep->v2_sleepq, &w,
                                                    has_timeout, timeout_ticks);
        if (prep_rc < 0)
        {
            spin_unlock_irqrestore(&ep->lock, flags);
            cred_put(sender_cred);
            ipc_cap_drop_inflight(cap_obj, cap_rights);
            object_dereference(ep_obj);
            return prep_rc;
        }

        w.sender_cred = sender_cred;
        sender_cred = NULL;
        wait_list_push_tail(&ep->v2_senders, &w);
        spin_unlock_irqrestore(&ep->lock, flags);
    }

    const int wake_status = sched_block_finish();
    rc = ipc_v2_wait_resolve(ep, &w, wake_status);

    /* The message (if delivered) handed its snapshot to the receiver. */
    cred_put(w.sender_cred);
    w.sender_cred = NULL;

    if (!is_call || rc < 0)
    {
        if (w.installed_fd >= 0)
            fd_close(w.installed_fd);
        object_dereference(ep_obj);
        return rc;
    }

    mupix_ipc_msg_t out;
    memset(&out, 0, sizeof(out));
    out.size = sizeof(out);
    out.version = MUPIX_IPC_V2_VERSION;
    out.flags = 0;
    out.proto = w.proto;
    out.cap_fd = w.installed_fd;
    out.cap_rights = (w.installed_fd >= 0) ? w.cap_rights : 0;
    out.deadline_ns = 0;
    for (int i = 0; i < 4; i++)
        out.words[i] = w.words[i];

    if (copy_to_user(user_msg, &out, sizeof(out)) < 0)
    {
        if (w.installed_fd >= 0)
            fd_close(w.installed_fd);
        object_dereference(ep_obj);
        return -EFAULT;
    }

    object_dereference(ep_obj);
    return 0;
}

int ipc_send_v2(int ep_fd, const mupix_ipc_msg_t *user_msg)
{
    return ipc_send_or_call_v2(ep_fd, (mupix_ipc_msg_t *)user_msg, 0);
}

int ipc_call_v2(int ep_fd, mupix_ipc_msg_t *user_msg)
{
    return ipc_send_or_call_v2(ep_fd, user_msg, 1);
}

/*
 * Publish the sender snapshot of a just-received message on the receiving
 * thread.  Only that thread touches the field, so no lock is needed; the
 * previous message's snapshot is dropped.
 */
static void ipc_peer_cred_publish(sched_task_t *task, cred_t *cred)
{
    cred_t *old;

    if (!task)
    {
        cred_put(cred);
        return;
    }
    old = task->ipc_peer_cred;
    task->ipc_peer_cred = cred;
    cred_put(old);
}

int ipc_peer_cred(const mupix_ipc_msg_t *user_msg, cred_info_t *out)
{
    sched_task_t *self = sched_get_current();
    mupix_ipc_msg_t msg;
    cred_info_t info;
    int rc;

    if (!self || !user_msg || !out)
        return -EFAULT;
    if (copy_from_user(&msg, user_msg, sizeof(msg)) < 0)
        return -EFAULT;
    rc = ipc_v2_validate_header(&msg);
    if (rc < 0)
        return rc;
    if (!self->ipc_peer_cred)
        return -ENOENT;
    if (!paging_user_range_ok((uintptr_t)out, sizeof(info), true))
        return -EFAULT;

    cred_info_from_cred(&info, self->ipc_peer_cred);
    if (copy_to_user(out, &info, sizeof(info)) < 0)
        return -EFAULT;
    return 0;
}

int ipc_recv_v2(int ep_fd, mupix_ipc_msg_t *user_msg)
{
    sched_task_t *self = sched_get_current();
    mupix_ipc_msg_t req;
    object_header_t *ep_obj = NULL;
    endpoint_body_t *ep;
    int has_timeout = 0;
    uint32_t timeout_ticks = 0;
    uint32_t flags;
    int rc;

    if (!self || !user_msg)
        return -EFAULT;

    if (!paging_user_range_ok((uintptr_t)user_msg, sizeof(req), true))
        return -EFAULT;

    if (copy_from_user(&req, user_msg, sizeof(req)) < 0)
        return -EFAULT;

    rc = ipc_v2_validate_header(&req);
    if (rc < 0)
        return rc;

    /* One outstanding reply per server thread at a time. */
    if (self->ipc_reply_to || self->ipc_reply_token != 0)
        return -EBUSY;

    rc = ipc_v2_endpoint_from_fd(ep_fd, OBJECT_ACCESS_IPC_RECV, &ep_obj);
    if (rc < 0)
        return rc;

    ep = object_body(ep_obj);
    if (!ep)
    {
        object_dereference(ep_obj);
        return -EINVAL;
    }

    if ((req.flags & MUPIX_IPC_FLAG_NONBLOCK) == 0)
    {
        rc = ipc_v2_deadline_to_ticks(req.flags, req.deadline_ns,
                                      &has_timeout, &timeout_ticks);
        if (rc < 0)
        {
            object_dereference(ep_obj);
            return rc;
        }
    }

    spin_lock_irqsave(&ep->lock, &flags);

    if (ep->dead)
    {
        spin_unlock_irqrestore(&ep->lock, flags);
        object_dereference(ep_obj);
        return -EPIPE;
    }

    ipc_wait_t *snd_w = wait_list_pop_head(&ep->v2_senders);
    if (snd_w)
    {
        sched_task_t *snd_task = snd_w->task;
        object_header_t *cap_obj = snd_w->cap_obj;
        const uint32_t cap_rights = snd_w->cap_rights;
        const uint64_t peer = snd_w->peer;
        const uint32_t proto = snd_w->proto;
        const uint8_t is_call = snd_w->is_call;
        cred_t *peer_cred = snd_w->sender_cred;
        uint64_t words[4];
        int new_fd = -1;

        for (int i = 0; i < 4; i++)
            words[i] = snd_w->words[i];

        snd_w->cap_obj = NULL;
        snd_w->sender_cred = NULL;
        snd_w->state = IPC_WAIT_DELIVERING;
        spin_unlock_irqrestore(&ep->lock, flags);

        if (cap_obj)
        {
            new_fd = fd_install_object_for_task(self, cap_obj, cap_rights);
            ipc_cap_inflight_release(cap_obj, cap_rights);
            if (new_fd < 0)
            {
                object_dereference(cap_obj);
                spin_lock_irqsave(&ep->lock, &flags);
                snd_w->result = ep->dead ? -EPIPE : new_fd;
                snd_w->state = IPC_WAIT_DONE;
                sched_wq_remove_wake(&ep->v2_sleepq, snd_task, snd_w->result);
                rc = snd_w->result;
                spin_unlock_irqrestore(&ep->lock, flags);
                cred_put(peer_cred);
                object_dereference(ep_obj);
                return rc;
            }
        }

        spin_lock_irqsave(&ep->lock, &flags);

        if (ep->dead)
        {
            spin_unlock_irqrestore(&ep->lock, flags);
            if (new_fd >= 0)
                fd_close(new_fd);
            spin_lock_irqsave(&ep->lock, &flags);
            snd_w->result = -EPIPE;
            snd_w->state = IPC_WAIT_DONE;
            sched_wq_remove_wake(&ep->v2_sleepq, snd_task, -EPIPE);
            spin_unlock_irqrestore(&ep->lock, flags);
            cred_put(peer_cred);
            object_dereference(ep_obj);
            return -EPIPE;
        }

        if (is_call)
        {
            const uint64_t tok = endpoint_alloc_token_locked(ep);
            snd_w->token = tok;
            snd_w->state = IPC_WAIT_AWAIT_REPLY;
            wait_list_push_tail(&ep->v2_reply_waiters, snd_w);

            self->ipc_reply_token = tok;
            self->ipc_reply_object = ep_obj;
            object_reference(ep_obj);
        }
        else
        {
            snd_w->result = 0;
            snd_w->state = IPC_WAIT_DONE;
            sched_wq_remove_wake(&ep->v2_sleepq, snd_task, 0);
        }

        spin_unlock_irqrestore(&ep->lock, flags);

        mupix_ipc_msg_t out;
        memset(&out, 0, sizeof(out));
        out.size = sizeof(out);
        out.version = MUPIX_IPC_V2_VERSION;
        out.flags = 0;
        out.proto = proto;
        out.cap_fd = new_fd;
        out.cap_rights = (new_fd >= 0) ? cap_rights : 0;
        out.deadline_ns = (req.flags & MUPIX_IPC_FLAG_PEER) ? peer : 0;
        for (int i = 0; i < 4; i++)
            out.words[i] = words[i];

        if (copy_to_user(user_msg, &out, sizeof(out)) < 0)
        {
            if (new_fd >= 0)
                fd_close(new_fd);
            if (self->ipc_reply_token != 0)
                ipc_abort_pending_reply(self);
            cred_put(peer_cred);
            object_dereference(ep_obj);
            return -EFAULT;
        }

        ipc_peer_cred_publish(self, peer_cred);
        object_dereference(ep_obj);
        return 0;
    }

    if (req.flags & MUPIX_IPC_FLAG_NONBLOCK)
    {
        spin_unlock_irqrestore(&ep->lock, flags);
        object_dereference(ep_obj);
        return -EAGAIN;
    }

    ipc_wait_t w;
    memset(&w, 0, sizeof(w));
    w.task = self;
    w.state = IPC_WAIT_QUEUED_RECV;
    w.installed_fd = -1;

    const int prep_rc = sched_ipc_block_prepare(&ep->v2_sleepq, &w,
                                                has_timeout, timeout_ticks);
    if (prep_rc < 0)
    {
        spin_unlock_irqrestore(&ep->lock, flags);
        object_dereference(ep_obj);
        return prep_rc;
    }

    wait_list_push_tail(&ep->v2_receivers, &w);
    spin_unlock_irqrestore(&ep->lock, flags);

    const int wake_status = sched_block_finish();
    rc = ipc_v2_wait_resolve(ep, &w, wake_status);
    if (rc < 0)
    {
        if (w.installed_fd >= 0)
            fd_close(w.installed_fd);
        if (self->ipc_reply_token != 0)
            ipc_abort_pending_reply(self);
        object_dereference(ep_obj);
        return rc;
    }

    cred_t *peer_cred = w.sender_cred;
    w.sender_cred = NULL;

    mupix_ipc_msg_t out;
    memset(&out, 0, sizeof(out));
    out.size = sizeof(out);
    out.version = MUPIX_IPC_V2_VERSION;
    out.flags = 0;
    out.proto = w.proto;
    out.cap_fd = w.installed_fd;
    out.cap_rights = (w.installed_fd >= 0) ? w.cap_rights : 0;
    out.deadline_ns = (req.flags & MUPIX_IPC_FLAG_PEER) ? w.peer : 0;
    for (int i = 0; i < 4; i++)
        out.words[i] = w.words[i];

    if (copy_to_user(user_msg, &out, sizeof(out)) < 0)
    {
        if (w.installed_fd >= 0)
            fd_close(w.installed_fd);
        if (self->ipc_reply_token != 0)
            ipc_abort_pending_reply(self);
        cred_put(peer_cred);
        object_dereference(ep_obj);
        return -EFAULT;
    }

    ipc_peer_cred_publish(self, peer_cred);
    object_dereference(ep_obj);
    return 0;
}

int ipc_reply_v2(const mupix_ipc_msg_t *user_msg)
{
    sched_task_t *self = sched_get_current();
    mupix_ipc_msg_t rep;
    object_header_t *ep_obj;
    endpoint_body_t *ep;
    object_header_t *cap_obj = NULL;
    uint32_t cap_rights = 0;
    uint64_t token;
    uint32_t flags;
    int rc;

    if (!self || !user_msg)
        return -EFAULT;

    if (copy_from_user(&rep, user_msg, sizeof(rep)) < 0)
        return -EFAULT;

    rc = ipc_v2_validate_header(&rep);
    if (rc < 0)
        return rc;

    /*
     * The received message is consumed by this reply (or rejected here):
     * its sender snapshot is no longer needed.
     */
    cred_put(self->ipc_peer_cred);
    self->ipc_peer_cred = NULL;

    if (rep.flags & MUPIX_IPC_FLAG_PEER)
        return -EINVAL;
    if (self->ipc_reply_token == 0 || !self->ipc_reply_object)
        return -EINVAL;

    if (rep.cap_fd != -1)
    {
        rc = fd_resolve_for_transfer(self, rep.cap_fd, rep.cap_rights,
                                     &cap_obj, &cap_rights);
        if (rc < 0)
            return rc;
        ipc_cap_inflight_acquire(cap_obj, cap_rights);
    }

    /* Consume the single-use reply capability attached to this thread. */
    token = self->ipc_reply_token;
    ep_obj = self->ipc_reply_object;
    self->ipc_reply_token = 0;
    self->ipc_reply_object = NULL;

    ep = object_body(ep_obj);
    if (!ep)
    {
        ipc_cap_drop_inflight(cap_obj, cap_rights);
        object_dereference(ep_obj);
        return -EPIPE;
    }

    spin_lock_irqsave(&ep->lock, &flags);

    ipc_wait_t *caller_w = NULL;
    for (ipc_wait_t *it = ep->v2_reply_waiters.head; it; it = it->next)
    {
        if (it->token == token)
        {
            caller_w = it;
            wait_list_remove(&ep->v2_reply_waiters, caller_w);
            break;
        }
    }

    if (!caller_w)
    {
        spin_unlock_irqrestore(&ep->lock, flags);
        ipc_cap_drop_inflight(cap_obj, cap_rights);
        object_dereference(ep_obj);
        return -EPIPE;
    }

    sched_task_t *caller_task = caller_w->task;
    int new_fd = -1;
    caller_w->state = IPC_WAIT_DELIVERING;
    spin_unlock_irqrestore(&ep->lock, flags);

    if (cap_obj)
    {
        new_fd = fd_install_object_for_task(caller_task, cap_obj, cap_rights);
        ipc_cap_inflight_release(cap_obj, cap_rights);
        if (new_fd < 0)
        {
            object_dereference(cap_obj);
            spin_lock_irqsave(&ep->lock, &flags);
            caller_w->installed_fd = -1;
            caller_w->result = new_fd;
            caller_w->state = IPC_WAIT_DONE;
            sched_wq_remove_wake(&ep->v2_sleepq, caller_task, new_fd);
            spin_unlock_irqrestore(&ep->lock, flags);
            object_dereference(ep_obj);
            return new_fd;
        }
    }

    spin_lock_irqsave(&ep->lock, &flags);
    caller_w->proto = rep.proto;
    for (int i = 0; i < 4; i++)
        caller_w->words[i] = rep.words[i];
    caller_w->installed_fd = new_fd;
    caller_w->cap_rights = (new_fd >= 0) ? cap_rights : 0;
    caller_w->result = 0;
    caller_w->state = IPC_WAIT_DONE;
    sched_wq_remove_wake(&ep->v2_sleepq, caller_task, 0);
    spin_unlock_irqrestore(&ep->lock, flags);

    object_dereference(ep_obj);
    return 0;
}

int ipc_cancel(uint32_t tid)
{
    return sched_ipc_cancel(tid);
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

int ipc_endpoint_read_obj(object_header_t *ep_obj, void *buf, size_t len,
                          size_t *done)
{
    uintptr_t msg[4];
    uintptr_t nbytes;
    int cap = -1;

    if (done)
        *done = 0;
    if (!buf || !done || !ep_obj)
        return -EINVAL;

    if (ipc_recv_words_obj(ep_obj, msg, &cap) < 0)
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

int ipc_endpoint_read(int fd, void *buf, size_t len, size_t *done)
{
    object_header_t *ep_obj = endpoint_object_from_fd(fd, OBJECT_ACCESS_READ);
    if (!ep_obj)
        return -EBADF;
    const int rc = ipc_endpoint_read_obj(ep_obj, buf, len, done);
    object_dereference(ep_obj);
    return rc;
}

int ipc_endpoint_write_obj(object_header_t *ep_obj, const void *buf,
                           size_t len, size_t *done)
{
    const uint8_t *src = (const uint8_t *)buf;
    size_t total = 0;

    if (done)
        *done = 0;
    if (!buf || !done || !ep_obj)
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
        if (ipc_send_obj(ep_obj, msg[0], msg[1], msg[2], msg[3],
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

int ipc_endpoint_write(int fd, const void *buf, size_t len, size_t *done)
{
    object_header_t *ep_obj = endpoint_object_from_fd(fd, OBJECT_ACCESS_WRITE);
    if (!ep_obj)
        return -EBADF;
    const int rc = ipc_endpoint_write_obj(ep_obj, buf, len, done);
    object_dereference(ep_obj);
    return rc;
}
