// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdlib.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

/*
 * User-space heap: a first-fit allocator on top of brk().
 *
 * Every block is preceded by a header holding its size, a free flag and
 * the next block pointer; blocks form one address-ordered list, so free
 * coalesces with both neighbours.  The heap grows with brk() in chunks.
 *
 * This file is part of the USER libc only: the kernel uses kmalloc() and
 * has no brk(), so it must never be linked into the kernel.
 */

typedef struct block
{
    size_t size;          /* payload bytes */
    int free;
    struct block *next;   /* next block, or NULL at the end of the heap */
} block_t;

#define HDR_SIZE ((size_t)((sizeof(block_t) + 15) & ~(size_t)15))
#define HEAP_CHUNK (64 * 1024)

static block_t *heap_head;
static uintptr_t heap_end; /* current brk() value */

/* Grow the heap by at least @need payload bytes; returns the new block. */
static block_t *heap_grow(size_t need)
{
    const size_t total = need + HDR_SIZE;
    const size_t grow = (total + HEAP_CHUNK - 1) & ~(HEAP_CHUNK - 1);
    const uintptr_t old = heap_end;
    const uintptr_t now = (uintptr_t)brk((void *)(old + grow));

    if (now != old + grow)
    {
        (void)brk((void *)old); /* undo a partial move */
        return NULL;
    }

    block_t *b = (block_t *)old;
    b->size = grow - HDR_SIZE;
    b->free = 1;
    b->next = NULL;
    heap_end = now;

    if (!heap_head)
    {
        heap_head = b;
    }
    else
    {
        block_t *tail = heap_head;
        while (tail->next)
            tail = tail->next;
        tail->next = b;
    }
    return b;
}

void *malloc(size_t size)
{
    if (size == 0)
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
                rest->next = b->next;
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

    b->free = 0;
    return (uint8_t *)b + HDR_SIZE;
}

void free(void *ptr)
{
    if (!ptr)
        return;

    block_t *b = (block_t *)((uint8_t *)ptr - HDR_SIZE);
    b->free = 1;

    /* Coalesce adjacent free blocks (the list is address-ordered). */
    for (block_t *it = heap_head; it; it = it->next)
    {
        while (it->free && it->next && it->next->free)
        {
            it->size += HDR_SIZE + it->next->size;
            it->next = it->next->next;
        }
    }
}

void *calloc(size_t n, size_t size)
{
    const size_t total = n * size;

    if (size != 0 && total / size != n)
        return NULL;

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

    block_t *b = (block_t *)((uint8_t *)ptr - HDR_SIZE);
    if (b->size >= size)
        return ptr;

    void *next = malloc(size);
    if (!next)
        return NULL;
    memcpy(next, ptr, b->size);
    free(ptr);
    return next;
}
