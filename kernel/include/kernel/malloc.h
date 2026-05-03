#ifndef MALLOC_H
#define MALLOC_H

#include "kernel/pmm.h"
#include "kernel/kmalloc.h"

/**
 * Combined Memory Management Header
 * 
 * Provides a unified interface for both the Physical Memory Manager (PMM)
 * and the Slab Heap Allocator (KMALLOC).
 */

/* Unified initialization */
void memory_init(void *arch_data);

/* Physical Frame Management (Wrappers) */
void frame_init(void);
uint32_t frame_alloc(void);
void frame_free(uint32_t frame);

/* Debugging */
void print_memory_map(void);

/* Legacy Type Definitions (for backward compatibility) */
typedef kmalloc_block_t MemoryBlock;
typedef pmm_region_t phys_region_t;

#endif
