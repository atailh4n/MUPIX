// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/console.h>
#include <kernel/debug.h>
#include <kernel/probe.h>
#include "kernel/kmalloc.h"
#include <kernel/pmm.h>
#include <kernel/panic.h>
#include <arch/memlayout.h>
#include <arch/spinlock.h>
#include <string.h>

/**
 * KMALLOC Implementation - First-Fit Linked-Block Heap Allocator
 *
 * A single contiguous physical span is carved into an address-ordered
 * doubly-linked list of variable-size blocks.  Each block carries a
 * private header followed by a payload; payloads are aligned to
 * _Alignof(max_align_t) so any scalar, pointer or struct can live there.
 *
 * Allocation is first-fit with splitting; free coalesces with the
 * physically adjacent neighbours, so adjacent free blocks never persist.
 * The list is address-ordered and its blocks exactly partition
 * [heap_start, heap_end), which is what lets kfree() validate a pointer
 * in O(1) instead of trusting it.
 *
 * This is a heap allocator, not a slab allocator: there are no size
 * classes or caches.  The name "slab" in older comments was wrong.
 *
 * OOM policy: kmalloc() returns NULL.  Callers that cannot continue
 * without the memory call kmalloc_fatal() (or check and panic).
 * Boot-time heap creation failure in kmalloc_init() panics explicitly.
 */

#define KMALLOC_ALIGN       ((size_t)_Alignof(max_align_t))
#define KMALLOC_ALIGN_MASK  (KMALLOC_ALIGN - 1)
#define KMALLOC_MIN_PAYLOAD (2u * sizeof(void *))
#define KMALLOC_FREE_BINS   16u

/* Intrusive free-list links stored inside a FREE block's payload (0 header overhead). */
typedef struct kmalloc_free_node {
    struct kmalloc_block *fprev;
    struct kmalloc_block *fnext;
} kmalloc_free_node_t;

/* Magic values to detect stale, double-freed or corrupt block headers. */
#define KMALLOC_MAGIC_LIVE   0x4B4D414Cu /* "KMAL" */
#define KMALLOC_MAGIC_ABSORBED 0x4B4D4652u /* "KMFR" absorbed by coalesce */

#define KMALLOC_FLAG_FREE 0x1u
#define KMALLOC_FLAGS_KNOWN (KMALLOC_FLAG_FREE)

typedef struct kmalloc_block {
    size_t size;                  /* payload bytes, multiple of KMALLOC_ALIGN */
    uint32_t magic;
    uint32_t flags;               /* KMALLOC_FLAG_* */
    struct kmalloc_block *prev;   /* address-ordered neighbour, or NULL */
    struct kmalloc_block *next;
} kmalloc_block_t;

/*
 * The public payload starts at block + KMALLOC_HDR_SIZE, which is the
 * header rounded up to the payload alignment.  Block addresses stay
 * aligned because the heap start is page-aligned and every block length
 * is a multiple of KMALLOC_ALIGN.
 */
#define KMALLOC_HDR_SIZE \
    ((sizeof(kmalloc_block_t) + KMALLOC_ALIGN_MASK) & ~KMALLOC_ALIGN_MASK)

_Static_assert((KMALLOC_ALIGN & KMALLOC_ALIGN_MASK) == 0,
               "KMALLOC_ALIGN must be a power of two");
_Static_assert(KMALLOC_ALIGN >= _Alignof(kmalloc_block_t),
               "payload alignment must also align the block header");
_Static_assert(KMALLOC_HDR_SIZE >= sizeof(kmalloc_block_t),
               "header rounding must not shrink the header");
_Static_assert((KMALLOC_HDR_SIZE & KMALLOC_ALIGN_MASK) == 0,
               "header must preserve payload alignment");

static kmalloc_block_t *heap_start = NULL;
static uintptr_t heap_end = 0;
static int heap_initialized = 0;
static kmalloc_block_t *free_bins[KMALLOC_FREE_BINS];
static uint32_t free_bin_mask = 0;

/*
 * One lock for the whole heap list.  Leaf lock: kmalloc/kfree never call
 * another subsystem while holding it (the heap is a fixed physical span
 * carved once by kmalloc_init).
 */
static spinlock_t heap_lock = SPINLOCK_INIT;

static inline uintptr_t block_payload(const kmalloc_block_t *block)
{
    return (uintptr_t)block + KMALLOC_HDR_SIZE;
}

static inline kmalloc_free_node_t *block_free_node(kmalloc_block_t *block)
{
    return (kmalloc_free_node_t *)block_payload(block);
}

/* Map block payload size to a segregated bin [0, KMALLOC_FREE_BINS - 1]. */
static uint32_t kmalloc_bin_index(size_t size)
{
    uint32_t bin = 0;
    size_t thresh = 32;

    while (bin + 1 < KMALLOC_FREE_BINS && size >= thresh)
    {
        thresh <<= 1;
        bin++;
    }
    return bin;
}

static void free_list_insert(kmalloc_block_t *block)
{
    const uint32_t bin = kmalloc_bin_index(block->size);
    kmalloc_block_t *head = free_bins[bin];
    kmalloc_free_node_t *node = block_free_node(block);

    node->fprev = NULL;
    node->fnext = head;
    if (head)
        block_free_node(head)->fprev = block;
    free_bins[bin] = block;
    free_bin_mask |= (1u << bin);
}

static void free_list_remove(kmalloc_block_t *block)
{
    const uint32_t bin = kmalloc_bin_index(block->size);
    kmalloc_free_node_t *node = block_free_node(block);

    if (node->fprev)
        block_free_node(node->fprev)->fnext = node->fnext;
    else
        free_bins[bin] = node->fnext;

    if (node->fnext)
        block_free_node(node->fnext)->fprev = node->fprev;

    node->fprev = NULL;
    node->fnext = NULL;

    if (!free_bins[bin])
        free_bin_mask &= ~(1u << bin);
}

static void report_bad_free(const char *why, uintptr_t ptr)
{
    /* A bad free is a probe event; the formatted line exists only in a
     * debug build.  The caller always panics with the short reason. */
    (void)why;
    probe_emit(PROBE_KMALLOC_BAD_FREE, ptr);
    KDEBUG_KMALLOC("kmalloc: %s at %p\n", why, (void *)ptr);
}

/**
 * kmalloc_init - Bootstrap the heap from physical memory
 *
 * Allocates a contiguous physical span from the PMM and turns it into a
 * single free block.  Failure here is fatal at boot: there is no heap to
 * fall back to, so the boot contract is an explicit panic.
 */
void kmalloc_init(size_t heap_size)
{
    if (heap_size < KMALLOC_HDR_SIZE + KMALLOC_MIN_PAYLOAD)
        panic("kmalloc: heap size too small");

    if (heap_size > (size_t)-1 - (PMM_FRAME_SIZE - 1))
        panic("kmalloc: heap size overflow");

    size_t num_frames = (heap_size + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE;
    const size_t min_scaled_frames = KMALLOC_DEFAULT_SIZE / PMM_FRAME_SIZE;

    phys_addr_t heap_phys = 0;
    while (!pmm_alloc_contiguous(num_frames, &heap_phys) || heap_phys == 0)
    {
        /* If a scaled-up boot heap (>4 MiB) hits physical fragmentation,
         * step down cleanly before falling back to a boot panic. */
        if (num_frames > min_scaled_frames)
        {
            num_frames >>= 1;
            if (num_frames < min_scaled_frames)
                num_frames = min_scaled_frames;
            continue;
        }
        panic("kmalloc: not enough contiguous physical memory for heap");
    }
    const size_t span = num_frames * PMM_FRAME_SIZE;

    /* The heap is a physical span from the PMM: reach it via the direct map. */
    const uintptr_t base = (uintptr_t)phys_to_virt(heap_phys);

    kmalloc_block_t *block = (kmalloc_block_t *)base;
    block->size    = span - KMALLOC_HDR_SIZE;
    block->magic   = KMALLOC_MAGIC_LIVE;
    block->flags   = KMALLOC_FLAG_FREE;
    block->prev    = NULL;
    block->next    = NULL;

    memset(free_bins, 0, sizeof(free_bins));
    free_bin_mask = 0;

    heap_start = block;
    heap_end   = base + span;
    free_list_insert(block);
    heap_initialized = 1;

    console_puts("[OK] kmalloc init"); console_putc('\n');
}

/**
 * kmalloc - Allocate memory using first-fit strategy
 *
 * Rounds the request up to the payload alignment, overflowing safely,
 * and splits the found block when the remainder can hold another block.
 * Returns NULL when no block is large enough or the size overflows.
 */
void *kmalloc(size_t size)
{
    if (!heap_initialized)
        return NULL;

    if (size < KMALLOC_MIN_PAYLOAD)
        size = KMALLOC_MIN_PAYLOAD;
    if (size > (size_t)-1 - KMALLOC_ALIGN_MASK)
        return NULL;
    size = (size + KMALLOC_ALIGN_MASK) & ~KMALLOC_ALIGN_MASK;

    uint32_t flags;
    spin_lock_irqsave(&heap_lock, &flags);

    /*
     * Segregated free-list lookup: check the exact bin first, then jump in
     * O(1) via bitmask to the smallest non-empty larger bin.
     */
    const uint32_t start_bin = kmalloc_bin_index(size);
    kmalloc_block_t *curr = NULL;

    for (kmalloc_block_t *cand = free_bins[start_bin]; cand;
         cand = block_free_node(cand)->fnext)
    {
        if (cand->size >= size)
        {
            curr = cand;
            break;
        }
    }

    if (!curr && start_bin + 1 < KMALLOC_FREE_BINS)
    {
        const uint32_t higher = free_bin_mask & (~0u << (start_bin + 1));
        if (higher != 0)
        {
            const uint32_t bin = (uint32_t)__builtin_ctz(higher);
            curr = free_bins[bin];
        }
    }

    if (curr)
    {
        free_list_remove(curr);

        const size_t remain = curr->size - size;
        if (remain >= KMALLOC_HDR_SIZE + KMALLOC_MIN_PAYLOAD)
        {
            kmalloc_block_t *split =
                (kmalloc_block_t *)(block_payload(curr) + size);
            split->size  = remain - KMALLOC_HDR_SIZE;
            split->magic = KMALLOC_MAGIC_LIVE;
            split->flags = KMALLOC_FLAG_FREE;
            split->prev  = curr;
            split->next  = curr->next;
            if (split->next)
                split->next->prev = split;

            curr->next  = split;
            curr->size  = size;
            free_list_insert(split);
        }

        curr->flags &= ~KMALLOC_FLAG_FREE;
        void *result = (void *)block_payload(curr);
        spin_unlock_irqrestore(&heap_lock, flags);
        return result;
    }

    spin_unlock_irqrestore(&heap_lock, flags);
    return NULL;
}

/**
 * kmalloc_fatal - Allocation that must succeed
 *
 * Explicit fatal policy for boot and critical paths.  Normal allocations
 * should use kmalloc() and handle NULL.
 */
void *kmalloc_fatal(size_t size, const char *what)
{
    void *ptr = kmalloc(size);
    if (!ptr)
    {
        console_puts("kmalloc: out of memory");
        if (what)
        {
            console_puts(" for ");
            console_puts(what);
        }
        console_putc('\n');
        panic("kmalloc: out of memory");
    }
    return ptr;
}

/*
 * Verify a candidate block header against the current heap state.
 * Caller holds heap_lock.  Every pointer dereference is range-checked
 * against the heap span first so a bogus pointer cannot fault.
 */
static bool block_is_valid_locked(const kmalloc_block_t *block, uintptr_t ptr)
{
    const uintptr_t addr = (uintptr_t)block;

    if (addr < (uintptr_t)heap_start || addr >= heap_end)
        return false;
    if (addr + KMALLOC_HDR_SIZE > heap_end)
        return false;
    if (block->magic != KMALLOC_MAGIC_LIVE)
        return false;
    if (block->flags & ~KMALLOC_FLAGS_KNOWN)
        return false;
    if ((block->size & KMALLOC_ALIGN_MASK) != 0)
        return false;

    const uintptr_t payload = block_payload(block);
    if (ptr != payload)
        return false;
    if (block->size > heap_end - payload)
        return false;

    if (block->prev)
    {
        const uintptr_t prev_addr = (uintptr_t)block->prev;
        if (prev_addr < (uintptr_t)heap_start || prev_addr >= addr)
            return false;
        if (prev_addr + KMALLOC_HDR_SIZE + block->prev->size != addr)
            return false;
        if (block->prev->next != block)
            return false;
    }
    else if (block != heap_start)
    {
        return false;
    }

    if (block->next)
    {
        const uintptr_t next_addr = (uintptr_t)block->next;
        if (next_addr <= addr || next_addr >= heap_end)
            return false;
        if (payload + block->size != next_addr)
            return false;
        if (block->next->prev != block)
            return false;
    }
    else if (payload + block->size != heap_end)
    {
        return false;
    }

    return true;
}

/**
 * kfree - Deallocate memory and coalesce adjacent free blocks
 *
 * Validates that @ptr is a live payload start (aligned, in the heap, with
 * an intact header whose list links match).  Invalid and double frees are
 * kernel bugs and panic with a diagnostic.  Freeing coalesces with the
 * physically adjacent free neighbours so no two adjacent free blocks
 * remain in the list.
 */
void kfree(void *ptr)
{
    if (!ptr)
        return;

    const uintptr_t p = (uintptr_t)ptr;

    if (!heap_initialized)
    {
        report_bad_free("free before heap initialization", p);
        panic("kmalloc: free before init");
    }

    if ((p & KMALLOC_ALIGN_MASK) != 0 ||
        p < (uintptr_t)heap_start + KMALLOC_HDR_SIZE || p >= heap_end)
    {
        report_bad_free("invalid pointer", p);
        panic("kmalloc: invalid free");
    }

    uint32_t flags;
    spin_lock_irqsave(&heap_lock, &flags);

    kmalloc_block_t *block = (kmalloc_block_t *)(p - KMALLOC_HDR_SIZE);
    if (!block_is_valid_locked(block, p))
    {
        spin_unlock_irqrestore(&heap_lock, flags);
        report_bad_free("not a live allocation", p);
        panic("kmalloc: invalid free");
    }

    if (block->flags & KMALLOC_FLAG_FREE)
    {
        spin_unlock_irqrestore(&heap_lock, flags);
        report_bad_free("double free", p);
        panic("kmalloc: double free");
    }

    block->flags |= KMALLOC_FLAG_FREE;

    /* Merge with the previous neighbour if it is free (always adjacent). */
    kmalloc_block_t *prev = block->prev;
    if (prev && (prev->flags & KMALLOC_FLAG_FREE))
    {
        free_list_remove(prev);
        prev->size += KMALLOC_HDR_SIZE + block->size;
        prev->next = block->next;
        if (block->next)
            block->next->prev = prev;

        block->magic = KMALLOC_MAGIC_ABSORBED;
        block->flags = 0;
        block->size  = 0;
        block->prev  = NULL;
        block->next  = NULL;
        block = prev;
    }

    /* Merge with the next neighbour if it is free (always adjacent). */
    kmalloc_block_t *next = block->next;
    if (next && (next->flags & KMALLOC_FLAG_FREE))
    {
        free_list_remove(next);
        block->size += KMALLOC_HDR_SIZE + next->size;
        block->next = next->next;
        if (next->next)
            next->next->prev = block;

        next->magic = KMALLOC_MAGIC_ABSORBED;
        next->flags = 0;
        next->size  = 0;
        next->prev  = NULL;
        next->next  = NULL;
    }

    free_list_insert(block);
    spin_unlock_irqrestore(&heap_lock, flags);
}
