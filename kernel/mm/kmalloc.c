#include "kernel/kmalloc.h"
#include <kernel/panic.h>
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

/**
 * kmalloc_init - Bootstrap the heap from physical regions
 *
 * Each usable physical region becomes a giant free block in our
 * linked list. Regions too small for a header + 1KB are skipped.
 */
void kmalloc_init(pmm_region_t *regions, int region_count)
{
    kmalloc_block_t *last_block = NULL;

    for (int i = 0; i < region_count; i++)
    {
        // Ensure region is large enough to be useful
        if (regions[i].end - regions[i].start < sizeof(kmalloc_block_t) + 1024)
        {
            continue;
        }

        kmalloc_block_t *block = (kmalloc_block_t *)regions[i].start;
        block->size = (regions[i].end - regions[i].start) - sizeof(kmalloc_block_t);
        block->is_free = 1;
        block->next = NULL;

        if (last_block)
        {
            last_block->next = block;
        }
        else
        {
            heap_start = block;
        }
        last_block = block;
    }

    if (!heap_start)
    {
        panic("KMALLOC: Failed to initialize heap (no usable regions)");
    }

    heap_initialized = 1;
    kprint("[OK] kmalloc init", GREEN, 1);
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
            return (void *)((uint32_t)curr + sizeof(kmalloc_block_t));
        }
        curr = curr->next;
    }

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
