/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_PIPE_H
#define KERNEL_PIPE_H

#include <stddef.h>
#include <stdint.h>

/**
 * Pipes (kernel/ipc/pipe.c).
 *
 * A pipe is one object of type "pipe" holding a 4 KiB byte ring, one wait
 * queue per direction and a lock.  pipe2() installs TWO descriptors to it in
 * the caller's fd table: the read end (granted OBJECT_ACCESS_READ) and the
 * write end (granted OBJECT_ACCESS_WRITE).  Both descriptors refer to the
 * same object, so the ring is shared, exactly like a POSIX pipe.
 *
 * END LIFETIME: the object manager reports every handle add/remove to the
 * type (object_type.handle_add/handle_remove).  The pipe counts handles per
 * grant, and when the last READ handle disappears it marks the read end
 * closed (writers then get -EPIPE); the last WRITE handle marks the write
 * end closed (readers then get EOF, 0).  This is exact across dup, dup2 and
 * fork, where several handles can name the same end.
 *
 * BLOCKING: a reader with no data and a live writer blocks on the read
 * queue; a writer with a full ring blocks on the write queue.  Both use the
 * two-phase form (sched_block_prepare under the pipe lock, unlock, then
 * sched_block_finish) with the documented order
 *
 *     pipe lock -> sched_state_lock
 *
 * O_NONBLOCK is a per-descriptor flag (process_t.fd_nonblock, set by
 * fcntl or pipe2): a non-blocking empty read or full write returns
 * -EAGAIN instead of blocking.
 *
 * The ring helpers below are pure (no arch or kernel dependency) and are
 * host-tested by tests/test_pipe.c.
 */

/* Capacity of the ring buffer, a page. */
#define PIPE_BUF_SIZE 4096u

/** The byte ring: @head is the read index, @tail the write index. */
typedef struct pipe_ring {
    uint8_t buf[PIPE_BUF_SIZE];
    uint32_t head;
    uint32_t tail;
    uint32_t used;
} pipe_ring_t;

/** pipe_ring_init - Empty the ring. */
static inline void pipe_ring_init(pipe_ring_t *ring)
{
    ring->head = 0;
    ring->tail = 0;
    ring->used = 0;
}

/** pipe_ring_count - Bytes currently stored. */
static inline uint32_t pipe_ring_count(const pipe_ring_t *ring)
{
    return ring->used;
}

/** pipe_ring_space - Bytes that can still be pushed. */
static inline uint32_t pipe_ring_space(const pipe_ring_t *ring)
{
    return PIPE_BUF_SIZE - ring->used;
}

/**
 * pipe_ring_push - Append up to @n bytes from @src
 *
 * Copies at most the free space (the ring never overwrites unread data)
 * and returns the number of bytes actually stored.  Wraps at the end.
 */
static inline uint32_t pipe_ring_push(pipe_ring_t *ring, const uint8_t *src,
                                      uint32_t n)
{
    const uint32_t space = pipe_ring_space(ring);
    if (n > space)
        n = space;

    for (uint32_t i = 0; i < n; i++) {
        ring->buf[ring->tail] = src[i];
        ring->tail = (ring->tail + 1) % PIPE_BUF_SIZE;
    }
    ring->used += n;
    return n;
}

/**
 * pipe_ring_pop - Remove up to @n bytes into @dst
 *
 * Copies at most the stored bytes and returns the number actually read.
 * Wraps at the end.
 */
static inline uint32_t pipe_ring_pop(pipe_ring_t *ring, uint8_t *dst,
                                     uint32_t n)
{
    if (n > ring->used)
        n = ring->used;

    for (uint32_t i = 0; i < n; i++) {
        dst[i] = ring->buf[ring->head];
        ring->head = (ring->head + 1) % PIPE_BUF_SIZE;
    }
    ring->used -= n;
    return n;
}

struct object_header;
struct object_type;

/** pipe_object_type - The "pipe" object type descriptor. */
struct object_type *pipe_object_type(void);

/**
 * pipe_create - Create a pipe and install both ends
 * @fds: receives { read end, write end } as fd numbers
 *
 * Returns 0 or a negative errno.  On failure no descriptor is installed.
 */
int pipe_create(int fds[2]);

/**
 * pipe_read - Read from the read end of @object
 * @nonblock: return -EAGAIN instead of blocking when empty
 * @done:     receives the byte count
 *
 * Returns 0 (with *done == 0 at EOF), -EAGAIN or another negative errno.
 */
int pipe_read(struct object_header *object, void *buf, size_t len,
              int nonblock, size_t *done);

/** pipe_write - Write to the write end of @object (same shape as read). */
int pipe_write(struct object_header *object, const void *buf, size_t len,
               int nonblock, size_t *done);

#endif /* KERNEL_PIPE_H */
