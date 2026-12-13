#include <kernel/pipe.h>

#include <kernel/errno.h>
#include <kernel/object.h>
#include <kernel/sched.h>
#include <kernel/task.h>

#include <arch/spinlock.h>
#include <arch/user.h>


/*
 * Pipes: one object, two handles (read and write end), a 4 KiB ring.
 *
 * LOCKING
 *  pipe_body.lock protects the ring, the closed flags and the end counts.
 *  The wait-queue lists themselves are protected by sched_state_lock (see
 *  sched.h), so the order is always
 *
 *      pipe lock -> sched_state_lock
 *
 *  The pipe lock is never held across sched_schedule(): a blocking
 *  operation prepares itself on the queue (sched_block_prepare), drops the
 *  lock, and only then switches (sched_block_finish).
 *
 * END ACCOUNTING
 *  The object manager calls handle_add/handle_remove for every handle,
 *  including the ones dup, dup2 and fork create.  Counting them per grant
 *  makes "the last reader closed" exact no matter how many handles name
 *  that end or in how many processes.
 */

typedef struct pipe_body {
    spinlock_t lock;
    pipe_ring_t ring;
    wait_queue_t readers;      /* blocked readers */
    wait_queue_t writers;      /* blocked writers */
    uint32_t read_refs;        /* live handles granted READ */
    uint32_t write_refs;       /* live handles granted WRITE */
    uint32_t read_closed;      /* last read handle gone */
    uint32_t write_closed;     /* last write handle gone */
} pipe_body_t;

static void pipe_destroy(object_header_t *object);

/* Wake every task on @queue with @status.  Caller holds the pipe lock. */
static void pipe_wake_all(wait_queue_t *queue, int status)
{
    sched_task_t *t;

    while ((t = sched_wq_pop(queue)) != NULL)
        sched_wake(t, status);
}

static void pipe_handle_add(object_header_t *object, uint32_t granted_access)
{
    pipe_body_t *pipe = object_body(object);
    uint32_t flags;

    spin_lock_irqsave(&pipe->lock, &flags);
    if (granted_access & OBJECT_ACCESS_READ)
        pipe->read_refs++;
    if (granted_access & OBJECT_ACCESS_WRITE)
        pipe->write_refs++;
    spin_unlock_irqrestore(&pipe->lock, flags);
}

static void pipe_handle_remove(object_header_t *object, uint32_t granted_access)
{
    pipe_body_t *pipe = object_body(object);
    uint32_t flags;

    spin_lock_irqsave(&pipe->lock, &flags);

    if ((granted_access & OBJECT_ACCESS_READ) && pipe->read_refs > 0) {
        if (--pipe->read_refs == 0) {
            pipe->read_closed = 1;
            /* Nobody can read any more: writers fail with EPIPE. */
            pipe_wake_all(&pipe->writers, -EPIPE);
        }
    }
    if ((granted_access & OBJECT_ACCESS_WRITE) && pipe->write_refs > 0) {
        if (--pipe->write_refs == 0) {
            pipe->write_closed = 1;
            /* Nobody can write any more: readers drain, then see EOF. */
            pipe_wake_all(&pipe->readers, 0);
        }
    }

    spin_unlock_irqrestore(&pipe->lock, flags);
}

static object_type_t pipe_type = {
    .name = "pipe",
    .parse = NULL, /* a pipe cannot contain a path */
    .destroy = pipe_destroy,
    .handle_add = pipe_handle_add,
    .handle_remove = pipe_handle_remove,
};

struct object_type *pipe_object_type(void)
{
    return &pipe_type;
}

/*
 * Last reference gone.  Both ends are closed by definition; wake anything
 * still queued so no task can be stranded on a dying object.
 */
static void pipe_destroy(object_header_t *object)
{
    pipe_body_t *pipe = object_body(object);
    uint32_t flags;

    spin_lock_irqsave(&pipe->lock, &flags);
    pipe->read_closed = 1;
    pipe->write_closed = 1;
    pipe_wake_all(&pipe->readers, -EPIPE);
    pipe_wake_all(&pipe->writers, -EPIPE);
    spin_unlock_irqrestore(&pipe->lock, flags);
}

int pipe_create(int fds[2])
{
    task_t *current = task_get_current();
    object_handle_table_t *table = task_handle_table();
    object_security_t security;
    object_header_t *object;
    pipe_body_t *pipe;
    handle_t read_end, write_end;
    int rc;

    if (!fds || !current || !table)
        return -EBADF;

    security.owner_id = current->uid;
    security.mode = OBJECT_ACCESS_ALL;

    object = object_create(&pipe_type, sizeof(pipe_body_t), &security);
    if (!object)
        return -ENOMEM;

    /* object_create() zeroes the body: ring empty, queues empty. */
    pipe = object_body(object);
    pipe->lock = (spinlock_t)SPINLOCK_INIT;
    pipe_ring_init(&pipe->ring);
    pipe->readers = (wait_queue_t)WAIT_QUEUE_INIT;
    pipe->writers = (wait_queue_t)WAIT_QUEUE_INIT;

    /*
     * Two handles on one object with explicit grants: READ for the read
     * end, WRITE for the write end.  The first insert consumes the
     * creation reference, the second needs its own.
     */
    rc = object_handle_insert_granted(table, object, OBJECT_ACCESS_READ,
                                      &read_end);
    if (rc != OBJ_OK) {
        object_dereference(object);
        return rc;
    }

    object_reference(object);
    rc = object_handle_insert_granted(table, object, OBJECT_ACCESS_WRITE,
                                      &write_end);
    if (rc != OBJ_OK) {
        object_dereference(object);
        object_close(table, read_end);
        return rc;
    }

    fds[0] = (int)read_end;
    fds[1] = (int)write_end;
    return 0;
}

int pipe_read(struct object_header *object, void *buf, size_t len,
              int nonblock, size_t *done)
{
    pipe_body_t *pipe;
    uint32_t flags;
    uint32_t n;

    if (!object || !buf || !done)
        return -EINVAL;

    *done = 0;
    if (len == 0)
        return 0;

    pipe = object_body(object);

    spin_lock_irqsave(&pipe->lock, &flags);
    for (;;) {
        if (pipe->ring.used > 0) {
            /*
             * @buf is user memory.  The syscall layer brackets the whole
             * call, but a block in between loses the arch's user-access
             * window (SUM on riscv64 is CPU state, not part of the task
             * context), so the copy is bracketed again here.
             */
            const uintptr_t old = arch_user_access_begin();
            n = pipe_ring_pop(&pipe->ring, (uint8_t *)buf, (uint32_t)len);
            arch_user_access_end(old);
            /* Space appeared: blocked writers may proceed. */
            pipe_wake_all(&pipe->writers, 0);
            spin_unlock_irqrestore(&pipe->lock, flags);
            *done = n;
            return 0;
        }

        /* Empty: EOF only when no writer can ever fill it again. */
        if (pipe->write_closed) {
            spin_unlock_irqrestore(&pipe->lock, flags);
            return 0;
        }

        if (nonblock) {
            spin_unlock_irqrestore(&pipe->lock, flags);
            return -EAGAIN;
        }

        sched_block_prepare(&pipe->readers);
        spin_unlock_irqrestore(&pipe->lock, flags);
        sched_block_finish();

        /* Woken (data or EOF arrived): re-check under the lock. */
        spin_lock_irqsave(&pipe->lock, &flags);
    }
}

int pipe_write(struct object_header *object, const void *buf, size_t len,
               int nonblock, size_t *done)
{
    pipe_body_t *pipe;
    uint32_t flags;
    uint32_t n;

    if (!object || !buf || !done)
        return -EINVAL;

    *done = 0;
    if (len == 0)
        return 0;

    pipe = object_body(object);

    spin_lock_irqsave(&pipe->lock, &flags);
    for (;;) {
        /* No reader left: the write can never be consumed. */
        if (pipe->read_closed) {
            spin_unlock_irqrestore(&pipe->lock, flags);
            return -EPIPE;
        }

        if (pipe->ring.used < PIPE_BUF_SIZE) {
            /* See pipe_read: re-bracket user access after any block. */
            const uintptr_t old = arch_user_access_begin();
            n = pipe_ring_push(&pipe->ring, (const uint8_t *)buf,
                               (uint32_t)len);
            arch_user_access_end(old);
            /* Data appeared: blocked readers may proceed. */
            pipe_wake_all(&pipe->readers, 0);
            spin_unlock_irqrestore(&pipe->lock, flags);
            *done = n;
            return 0;
        }

        if (nonblock) {
            spin_unlock_irqrestore(&pipe->lock, flags);
            return -EAGAIN;
        }

        sched_block_prepare(&pipe->writers);
        spin_unlock_irqrestore(&pipe->lock, flags);
        sched_block_finish();

        spin_lock_irqsave(&pipe->lock, &flags);
    }
}
