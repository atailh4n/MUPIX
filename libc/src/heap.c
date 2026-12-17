// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdlib.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/*
 * User-space heap: thread-safe doubly-linked first-fit allocator on brk().
 *
 * Every block carries prev/next boundary links so free() coalesces with
 * adjacent neighbours in O(1) and heap_grow() appends in O(1).  An atomic
 * lock serializes multi-threaded allocations cleanly.
 */

typedef struct block
{
    size_t size;          /* payload bytes */
    int free;
    struct block *prev;   /* previous block in address order, or NULL */
    struct block *next;   /* next block in address order, or NULL */
} block_t;

#define HDR_SIZE ((size_t)((sizeof(block_t) + 15) & ~(size_t)15))
#define HEAP_CHUNK ((size_t)(64 * 1024))

static block_t *heap_head;
static block_t *heap_tail;
static uintptr_t heap_end; /* current brk() value */
static volatile int heap_lock;

static void heap_lock_acquire(void)
{
    unsigned int spins = 0;

    while (__atomic_exchange_n(&heap_lock, 1, __ATOMIC_ACQUIRE))
    {
        if (++spins >= 64)
        {
            spins = 0;
            sleep(0);
        }
#if defined(__i386__) || defined(__x86_64__)
        __asm__ volatile("pause");
#endif
    }
}

static void heap_lock_release(void)
{
    __atomic_store_n(&heap_lock, 0, __ATOMIC_RELEASE);
}

/* Grow the heap by at least @need payload bytes; returns the new block. */
static block_t *heap_grow(size_t need)
{
    if (need > (size_t)-1 - HDR_SIZE - HEAP_CHUNK)
        return NULL;

    const size_t total = need + HDR_SIZE;
    const size_t grow = (total + HEAP_CHUNK - 1) & ~(HEAP_CHUNK - 1);
    const uintptr_t old = heap_end;
    if (old > (uintptr_t)-1 - grow)
        return NULL;

    const uintptr_t now = (uintptr_t)brk((void *)(old + grow));
    if (now != old + grow)
    {
        (void)brk((void *)old); /* undo a partial move */
        return NULL;
    }

    block_t *b = (block_t *)old;
    b->size = grow - HDR_SIZE;
    b->free = 1;
    b->prev = heap_tail;
    b->next = NULL;
    heap_end = now;

    if (!heap_head)
        heap_head = b;
    else
        heap_tail->next = b;
    heap_tail = b;
    return b;
}

static void *malloc_locked(size_t size)
{
    if (size == 0)
        return NULL;
    if (size > (size_t)-1 - HDR_SIZE - HEAP_CHUNK - 15)
        return NULL;

    if (heap_end == 0)
        heap_end = (uintptr_t)brk(0);
    size = (size + 15) & ~(size_t)15;

    for (block_t *b = heap_head; b; b = b->next)
    {
        if (b->free && b->size >= size)
        {
            /* Split when the remainder can hold a header plus payload. */
            if (b->size >= size + HDR_SIZE + 16)
            {
                block_t *rest = (block_t *)((uint8_t *)b + HDR_SIZE + size);
                rest->size = b->size - size - HDR_SIZE;
                rest->free = 1;
                rest->prev = b;
                rest->next = b->next;
                if (rest->next)
                    rest->next->prev = rest;
                else
                    heap_tail = rest;
                b->next = rest;
                b->size = size;
            }
            b->free = 0;
            return (uint8_t *)b + HDR_SIZE;
        }
    }

    block_t *b = heap_grow(size);
    if (!b)
        return NULL;

    if (b->size >= size + HDR_SIZE + 16)
    {
        block_t *rest = (block_t *)((uint8_t *)b + HDR_SIZE + size);
        rest->size = b->size - size - HDR_SIZE;
        rest->free = 1;
        rest->prev = b;
        rest->next = NULL;
        b->next = rest;
        b->size = size;
        heap_tail = rest;
    }

    b->free = 0;
    return (uint8_t *)b + HDR_SIZE;
}

static void free_locked(void *ptr)
{
    if (!ptr)
        return;

    block_t *b = (block_t *)((uint8_t *)ptr - HDR_SIZE);
    b->free = 1;

    /* O(1) coalescing with physically adjacent neighbours. */
    if (b->next && b->next->free)
    {
        block_t *nxt = b->next;
        b->size += HDR_SIZE + nxt->size;
        b->next = nxt->next;
        if (b->next)
            b->next->prev = b;
        else
            heap_tail = b;
    }
    if (b->prev && b->prev->free)
    {
        block_t *prv = b->prev;
        prv->size += HDR_SIZE + b->size;
        prv->next = b->next;
        if (prv->next)
            prv->next->prev = prv;
        else
            heap_tail = prv;
    }
}

void *malloc(size_t size)
{
    heap_lock_acquire();
    void *p = malloc_locked(size);
    heap_lock_release();
    return p;
}

void free(void *ptr)
{
    if (!ptr)
        return;
    heap_lock_acquire();
    free_locked(ptr);
    heap_lock_release();
}

void *calloc(size_t n, size_t size)
{
    if (size != 0 && n > (size_t)-1 / size)
        return NULL;
    const size_t total = n * size;

    void *p = malloc(total);
    if (p)
        memset(p, 0, total);
    return p;
}

void *realloc(void *ptr, size_t size)
{
    if (!ptr)
        return malloc(size);
    if (size == 0)
    {
        free(ptr);
        return NULL;
    }

    heap_lock_acquire();
    block_t *b = (block_t *)((uint8_t *)ptr - HDR_SIZE);
    if (b->size >= size)
    {
        heap_lock_release();
        return ptr;
    }
    const size_t old_size = b->size;
    void *next = malloc_locked(size);
    if (!next)
    {
        heap_lock_release();
        return NULL;
    }
    memcpy(next, ptr, old_size);
    free_locked(ptr);
    heap_lock_release();
    return next;
}
