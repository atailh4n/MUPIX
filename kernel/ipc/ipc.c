#include <kernel/ipc.h>

#include <kernel/object.h>
#include <kernel/sched.h>
#include <kernel/task.h>

#include <arch/paging.h>
#include <arch/spinlock.h>
#include <arch/user.h>

/*
 * Endpoint objects and synchronous message IPC (IPC-1).
 *
 * LOCKING
 *  One spinlock per endpoint protects its two wait queues and the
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
 * MESSAGE COPY
 *  Words are staged in the sender's or receiver's task descriptor
 *  (ipc_msg), which is kernel memory in every address space.  Only the
 *  final copy to the receiver's user buffer touches user memory, in the
 *  receiver's own context (SUM bracketed on riscv64).
 */

typedef struct endpoint_body
{
    spinlock_t lock;
    wait_queue_t senders;
    wait_queue_t receivers;
} endpoint_body_t;

static void endpoint_destroy(object_header_t *object);

static object_type_t endpoint_object_type = {
    .name = "endpoint",
    .parse = NULL, /* an endpoint cannot contain a path */
    .destroy = endpoint_destroy,
};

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

    spin_unlock_irqrestore(&ep->lock, flags);
}

int ipc_endpoint_create(void)
{
    task_t *current = task_get_current();
    object_handle_table_t *table = task_handle_table();
    object_security_t security;
    object_header_t *object;
    endpoint_body_t *ep;
    handle_t handle;

    if (!current || !table)
        return -1;

    security.owner_id = current->uid;
    security.mode = OBJECT_ACCESS_ALL;

    object = object_create(&endpoint_object_type, sizeof(endpoint_body_t),
                           &security);
    if (!object)
        return -1;

    /* object_create() zeroes the body: unlocked lock, empty queues. */
    ep = object_body(object);
    ep->lock = (spinlock_t)SPINLOCK_INIT;
    ep->senders = (wait_queue_t)WAIT_QUEUE_INIT;
    ep->receivers = (wait_queue_t)WAIT_QUEUE_INIT;

    if (object_insert_handle(object, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE,
                             current->uid, table, &handle, NULL) != OBJ_OK)
    {
        object_dereference(object);
        return -1;
    }

    return (int)handle;
}

/* Resolve @fd to an endpoint body, requiring @access on the handle. */
static endpoint_body_t *endpoint_from_fd(int fd, uint32_t access)
{
    object_handle_table_t *table;
    object_header_t *object;

    if (fd <= 0)
        return NULL;

    table = task_handle_table();
    if (!table)
        return NULL;

    object = object_from_handle(table, (handle_t)fd, access);
    if (!object || object->type != &endpoint_object_type)
        return NULL;

    return object_body(object);
}

/* Copy the staged message to the receiver's validated user buffer. */
static int ipc_copy_out(const sched_task_t *self, uintptr_t *user_buf)
{
    const uintptr_t old = arch_user_access_begin();

    for (int i = 0; i < 4; i++)
        user_buf[i] = self->ipc_msg[i];

    arch_user_access_end(old);
    return 0;
}

int ipc_send(int fd, uintptr_t m0, uintptr_t m1, uintptr_t m2, uintptr_t m3)
{
    endpoint_body_t *ep = endpoint_from_fd(fd, OBJECT_ACCESS_WRITE);
    sched_task_t *self = sched_get_current();
    sched_task_t *receiver;
    uint32_t flags;

    if (!ep || !self)
        return -1;

    spin_lock_irqsave(&ep->lock, &flags);

    receiver = sched_wq_pop(&ep->receivers);
    if (receiver)
    {
        receiver->ipc_msg[0] = m0;
        receiver->ipc_msg[1] = m1;
        receiver->ipc_msg[2] = m2;
        receiver->ipc_msg[3] = m3;
        sched_wake(receiver, 0);
        spin_unlock_irqrestore(&ep->lock, flags);
        return 0; /* handed off: the receiver may not have copied it yet */
    }

    /* No receiver: stage in our own descriptor and block as a sender. */
    self->ipc_msg[0] = m0;
    self->ipc_msg[1] = m1;
    self->ipc_msg[2] = m2;
    self->ipc_msg[3] = m3;

    sched_block_prepare(&ep->senders);
    spin_unlock_irqrestore(&ep->lock, flags);

    return sched_block_finish();
}

int ipc_recv(int fd, uintptr_t *user_buf)
{
    endpoint_body_t *ep = endpoint_from_fd(fd, OBJECT_ACCESS_READ);
    sched_task_t *self = sched_get_current();
    sched_task_t *sender;
    uint32_t flags;
    int status;

    if (!ep || !self || !user_buf)
        return -1;

    /* Validate once, in the receiver's own context, before blocking. */
    if (!paging_user_range_ok((uintptr_t)user_buf, sizeof(uintptr_t) * 4, true))
        return -1;

    spin_lock_irqsave(&ep->lock, &flags);

    sender = sched_wq_pop(&ep->senders);
    if (sender)
    {
        for (int i = 0; i < 4; i++)
            self->ipc_msg[i] = sender->ipc_msg[i];
        sched_wake(sender, 0);
        spin_unlock_irqrestore(&ep->lock, flags);
        return ipc_copy_out(self, user_buf);
    }

    /*
     * Nobody to take from: block as a receiver.  The sender that wakes us
     * fills self->ipc_msg before sched_wake(), so after resume the message
     * is already in kernel memory; we only copy it out.
     */
    self->ipc_user_buf = user_buf;
    sched_block_prepare(&ep->receivers);
    spin_unlock_irqrestore(&ep->lock, flags);

    status = sched_block_finish();
    user_buf = self->ipc_user_buf; /* survives the switch on our stack/desc */
    self->ipc_user_buf = NULL;

    if (status < 0)
        return -1;

    return ipc_copy_out(self, user_buf);
}
