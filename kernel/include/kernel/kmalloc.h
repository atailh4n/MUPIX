#ifndef KMALLOC_H
#define KMALLOC_H

#include <stdint.h>
#include <stddef.h>
#include "kernel/pmm.h"

/**
 * kmalloc_block_t - Header for each heap allocation block
 * @size: Size of the usable data area (excluding header)
 * @is_free: 1 if block is available, 0 if allocated
 * @next: Pointer to next block in the free list
 */
typedef struct kmalloc_block {
    size_t size;
    int is_free;
    struct kmalloc_block *next;
} kmalloc_block_t;

/**
 * kmalloc_init - Initialize the slab/heap allocator
 * @regions: Array of physical memory regions to use for heap
 * @region_count: Number of regions
 * 
 * Builds the initial free list from available physical regions.
 */
void kmalloc_init(pmm_region_t *regions, int region_count);

/**
 * kmalloc - Allocate kernel memory
 * @size: Number of bytes to allocate
 * @return: Pointer to allocated memory, or NULL
 */
void *kmalloc(size_t size);

/**
 * kfree - Free kernel memory
 * @ptr: Pointer to memory previously allocated by kmalloc
 * 
 * Marks the block as free and performs one-pass coalescing.
 */
void kfree(void *ptr);

/**
 * print_heap_map - Debug function to print heap status
 */
void print_heap_map(void);

#endif
