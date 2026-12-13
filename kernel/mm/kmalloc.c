#include <kernel/console.h>
#include "kernel/kmalloc.h"
#include <kernel/pmm.h>
#include <kernel/panic.h>
#include <arch/memlayout.h>
#include <arch/spinlock.h>
#include <arch/vga.h>
#include <string.h>

/**
 * KMALLOC Implementation - First-Fit Slab Allocator
 *
 * This allocator manages kernel heap memory using a linked list of blocks.
 * It uses a first-fit strategy for allocation and performs one-pass
 * coalescing during deallocation to prevent fragmentation.
 */

static kmalloc_block_t *heap_start = NULL;
static int heap_initialized = 0;

/*
 * One lock for the whole heap list.  Leaf lock: kmalloc/kfree never call
 * another subsystem while holding it (the heap is a fixed physical span
 * carved once by kmalloc_init).
 */
static spinlock_t heap_lock;

/**
 * kmalloc_init - Bootstrap the heap from physical regions
 *
 * Each usable physical region becomes a giant free block in our
 * linked list. Regions too small for a header + 1KB are skipped.
 */
void kmalloc_init(size_t heap_size)
{
    size_t num_frames = (heap_size + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE;
    phys_addr_t heap_phys;

    if (!pmm_alloc_contiguous(num_frames, &heap_phys))
    {
        panic("kmalloc: not enough contiguous physical memory for heap");
    }

    /* The heap is a physical span from the PMM: reach it via the direct map. */
    kmalloc_block_t *block = (kmalloc_block_t *)phys_to_virt(heap_phys);
    block->size    = (num_frames * PMM_FRAME_SIZE) - sizeof(kmalloc_block_t);
    block->is_free = 1;
    block->next    = NULL;

    heap_start = block;
    heap_initialized = 1;

    console_puts("[OK] kmalloc init"); console_putc('\n');
}
/**
 * kmalloc - Allocate memory using first-fit strategy
 *
 * Aligns allocations to 4-byte boundaries for CPU efficiency.
 * If a block is significantly larger than requested, it is split.
 */
void *kmalloc(size_t size)
{
    if (!heap_initialized)
        return NULL;

    uint32_t flags;
    spin_lock_irqsave(&heap_lock, &flags);

    // Align size to 4 bytes
    size = (size + 3) & ~3;

    kmalloc_block_t *curr = heap_start;
    while (curr)
    {
        if (curr->is_free && curr->size >= size)
        {
            // Can we split this block?
            // Need space for header + at least 8 bytes of data
            if (curr->size > size + sizeof(kmalloc_block_t) + 8)
            {
                kmalloc_block_t *new_block = (kmalloc_block_t *)((uint32_t)curr + sizeof(kmalloc_block_t) + size);
                new_block->size = curr->size - size - sizeof(kmalloc_block_t);
                new_block->is_free = 1;
                new_block->next = curr->next;

                curr->size = size;
                curr->next = new_block;
            }

            curr->is_free = 0;
            spin_unlock_irqrestore(&heap_lock, flags);
            return (void *)((uint32_t)curr + sizeof(kmalloc_block_t));
        }
        curr = curr->next;
    }

    spin_unlock_irqrestore(&heap_lock, flags);
    panic("KMALLOC: Heap exhausted (Out of Memory)");
    return NULL;
}

/**
 * kfree - Deallocate memory and coalesce adjacent free blocks
 *
 * One-pass coalescing: If the next block in the list is physically
 * adjacent AND also free, merge them.
 */
void kfree(void *ptr)
{
    if (!ptr)
        return;

    uint32_t flags;
    spin_lock_irqsave(&heap_lock, &flags);

    kmalloc_block_t *block = (kmalloc_block_t *)((uint32_t)ptr - sizeof(kmalloc_block_t));
    block->is_free = 1;

    // One-pass coalescing
    kmalloc_block_t *curr = heap_start;
    while (curr && curr->next)
    {
        if (curr->is_free && curr->next->is_free)
        {
            // Check if they are physically adjacent
            if ((uint32_t)curr + sizeof(kmalloc_block_t) + curr->size == (uint32_t)curr->next)
            {
                curr->size += sizeof(kmalloc_block_t) + curr->next->size;
                curr->next = curr->next->next;
                // Don't advance curr, check if new next can also be merged
                continue;
            }
        }
        curr = curr->next;
    }

    spin_unlock_irqrestore(&heap_lock, flags);
}

/**
 * print_heap_map - Diagnostic dump of heap state
 */
void print_heap_map(void)
{
    kmalloc_block_t *curr = heap_start;
    // Note: kprint would be used here, but we'll leave it as a placeholder
    // to avoid depending on tty/vga in this module if possible.
    (void)curr;
}
