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
 * User-space heap: thread-safe 16-bin segregated free-list allocator on brk().
 *
 * Every block carries prev/next physical boundary links for O(1) neighbour
 * coalescing and magic/bounds validation, while FREE blocks store intrusive
 * doubly-linked free-list pointers inside their >=16-byte payload so lookup
 * runs in O(1) via a 16-bit non-empty bin bitmask.
 */

#define HEAP_MAGIC_LIVE     0x4D554850u /* "MUHP" */
#define HEAP_MAGIC_ABSORBED 0x4D554652u /* "MUFR" */
#define HEAP_FREE_BINS      16u
#define HEAP_MIN_PAYLOAD    ((size_t)16u)
#define HEAP_CHUNK          ((size_t)(64 * 1024))

typedef struct block
{
    size_t size;          /* payload bytes (16-byte aligned, >= 16) */
    uint32_t magic;
    uint32_t free;        /* 1 = free, 0 = allocated */
    struct block *prev;   /* previous block in address order, or NULL */
    struct block *next;   /* next block in address order, or NULL */
} block_t;

typedef struct free_node
{
    block_t *fprev;
    block_t *fnext;
} free_node_t;

#define HDR_SIZE ((size_t)((sizeof(block_t) + 15) & ~(size_t)15))

_Static_assert(sizeof(free_node_t) <= HEAP_MIN_PAYLOAD,
               "free_node_t must fit inside minimum 16-byte payload");

static block_t *heap_head;
static block_t *heap_tail;
static uintptr_t heap_base;
static uintptr_t heap_end; /* current brk() value */
static block_t *free_bins[HEAP_FREE_BINS];
static uint32_t free_bin_mask;
static volatile int heap_lock;

static inline free_node_t *block_free_node(block_t *b)
{
    return (free_node_t *)((uint8_t *)b + HDR_SIZE);
}

static uint32_t heap_bin_index(size_t size)
{
    uint32_t bin = 0;
    size_t limit = HEAP_MIN_PAYLOAD;

    while (bin + 1u < HEAP_FREE_BINS && size > limit)
    {
        limit <<= 1;
        bin++;
    }
    return bin;
}

static void free_list_insert(block_t *b)
{
    const uint32_t bin = heap_bin_index(b->size);
    free_node_t *fn = block_free_node(b);
    block_t *head = free_bins[bin];

    fn->fprev = NULL;
    fn->fnext = head;
    if (head)
        block_free_node(head)->fprev = b;
    free_bins[bin] = b;
    free_bin_mask |= (1u << bin);
}

static void free_list_remove(block_t *b)
{
    const uint32_t bin = heap_bin_index(b->size);
    free_node_t *fn = block_free_node(b);

    if (fn->fprev)
        block_free_node(fn->fprev)->fnext = fn->fnext;
    else
        free_bins[bin] = fn->fnext;

    if (fn->fnext)
        block_free_node(fn->fnext)->fprev = fn->fprev;

    fn->fprev = NULL;
    fn->fnext = NULL;

    if (!free_bins[bin])
        free_bin_mask &= ~(1u << bin);
}

static block_t *free_list_find(size_t size)
{
    const uint32_t start_bin = heap_bin_index(size);

    /* First check the exact size-class bin (blocks may be smaller or larger). */
    for (block_t *b = free_bins[start_bin]; b; b = block_free_node(b)->fnext)
    {
        if (b->size >= size)
            return b;
    }

    /* Any non-empty strictly larger bin is guaranteed to satisfy @size in O(1). */
    if (start_bin + 1u < HEAP_FREE_BINS)
    {
        const uint32_t mask = free_bin_mask & ~((1u << (start_bin + 1u)) - 1u);
        if (mask != 0)
        {
            const uint32_t bin = (uint32_t)__builtin_ctz(mask);
            return free_bins[bin];
        }
    }

    return NULL;
}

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

static block_t *block_validate_live(void *ptr)
{
    if (!ptr || heap_base == 0)
        return NULL;

    const uintptr_t p = (uintptr_t)ptr;
    if ((p & 15u) != 0 || p < heap_base + HDR_SIZE || p >= heap_end)
        return NULL;

    block_t *b = (block_t *)(p - HDR_SIZE);
    if (b->magic != HEAP_MAGIC_LIVE || b->free != 0)
        return NULL;
    if (b->size < HEAP_MIN_PAYLOAD || (b->size & 15u) != 0 ||
        b->size > heap_end - p)
        return NULL;
    return b;
}

/* Split @b (currently NOT on any free list) if remainder holds header + 16B. */
static void block_split_live(block_t *b, size_t size)
{
    if (b->size < size + HDR_SIZE + HEAP_MIN_PAYLOAD)
        return;

    block_t *rest = (block_t *)((uint8_t *)b + HDR_SIZE + size);
    rest->size = b->size - size - HDR_SIZE;
    rest->magic = HEAP_MAGIC_LIVE;
    rest->free = 1;
    rest->prev = b;
    rest->next = b->next;
    if (rest->next)
        rest->next->prev = rest;
    else
        heap_tail = rest;
    b->next = rest;
    b->size = size;
    free_list_insert(rest);
}

/* Grow the heap by at least @need payload bytes; returns a free block NOT on any free list. */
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

    if (heap_base == 0)
        heap_base = old;
    heap_end = now;

    /* Coalesce directly into a physically contiguous free tail block. */
    if (heap_tail && heap_tail->free &&
        (uintptr_t)heap_tail + HDR_SIZE + heap_tail->size == old)
    {
        block_t *t = heap_tail;
        free_list_remove(t);
        t->size += grow;
        return t;
    }

    block_t *b = (block_t *)old;
    b->size = grow - HDR_SIZE;
    b->magic = HEAP_MAGIC_LIVE;
    b->free = 1;
    b->prev = heap_tail;
    b->next = NULL;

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
    {
        heap_end = (uintptr_t)brk(0);
        if (heap_end == 0 || heap_end == (uintptr_t)-1)
        {
            heap_end = 0;
            return NULL;
        }
        /* Align initial break to 16 bytes so every payload is 16-byte aligned. */
        const uintptr_t aligned = (heap_end + 15u) & ~(uintptr_t)15u;
        if (aligned != heap_end)
        {
            const uintptr_t moved = (uintptr_t)brk((void *)aligned);
            if (moved != aligned)
                return NULL;
            heap_end = moved;
        }
        heap_base = heap_end;
    }

    size = (size + 15u) & ~(size_t)15u;
    if (size < HEAP_MIN_PAYLOAD)
        size = HEAP_MIN_PAYLOAD;

    block_t *b = free_list_find(size);
    if (b)
    {
        free_list_remove(b);
    }
    else
    {
        b = heap_grow(size);
        if (!b)
            return NULL;
    }

    b->free = 0;
    block_split_live(b, size);
    return (uint8_t *)b + HDR_SIZE;
}

static void free_locked(void *ptr)
{
    block_t *b = block_validate_live(ptr);
    if (!b)
        return;

    b->free = 1;

    /* O(1) coalescing with physically contiguous adjacent free neighbours. */
    if (b->next && b->next->free && b->next->magic == HEAP_MAGIC_LIVE &&
        (uint8_t *)b + HDR_SIZE + b->size == (uint8_t *)b->next)
    {
        block_t *nxt = b->next;
        free_list_remove(nxt);
        b->size += HDR_SIZE + nxt->size;
        b->next = nxt->next;
        if (b->next)
            b->next->prev = b;
        else
            heap_tail = b;
        nxt->magic = HEAP_MAGIC_ABSORBED;
    }

    if (b->prev && b->prev->free && b->prev->magic == HEAP_MAGIC_LIVE &&
        (uint8_t *)b->prev + HDR_SIZE + b->prev->size == (uint8_t *)b)
    {
        block_t *prv = b->prev;
        free_list_remove(prv);
        prv->size += HDR_SIZE + b->size;
        prv->next = b->next;
        if (prv->next)
            prv->next->prev = prv;
        else
            heap_tail = prv;
        b->magic = HEAP_MAGIC_ABSORBED;
        b = prv;
    }

    free_list_insert(b);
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
    if (size > (size_t)-1 - HDR_SIZE - HEAP_CHUNK - 15)
        return NULL;

    const size_t aligned = (size + 15u) & ~(size_t)15u;

    heap_lock_acquire();
    block_t *b = block_validate_live(ptr);
    if (!b)
    {
        heap_lock_release();
        return NULL;
    }
    if (b->size >= aligned)
    {
        block_split_live(b, aligned);
        heap_lock_release();
        return ptr;
    }

    /* Try in-place expansion into a contiguous free next neighbour. */
    if (b->next && b->next->free && b->next->magic == HEAP_MAGIC_LIVE &&
        (uint8_t *)b + HDR_SIZE + b->size == (uint8_t *)b->next &&
        b->size + HDR_SIZE + b->next->size >= aligned)
    {
        block_t *nxt = b->next;
        free_list_remove(nxt);
        b->size += HDR_SIZE + nxt->size;
        b->next = nxt->next;
        if (b->next)
            b->next->prev = b;
        else
            heap_tail = b;
        nxt->magic = HEAP_MAGIC_ABSORBED;
        block_split_live(b, aligned);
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
