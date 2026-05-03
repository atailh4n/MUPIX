#include "kernel/pmm.h"
#include "kernel/kmalloc.h"

/**
 * Memory Subsystem Compatibility Wrapper
 * 
 * This file provides a unified interface for the PMM and KMALLOC subsystems,
 * ensuring backward compatibility with older kernel code that expects a
 * single memory_init() or frame_alloc().
 */

/**
 * memory_init - Global memory subsystem initialization
 * @mbi: Multiboot info pointer
 */
void memory_init(void *mbi) {
    // 1. Initialize Physical Memory Manager (carves pool, parses MMAP)
    pmm_init(mbi);
    
    // 2. Initialize Slab Allocator from remaining regions
    int count;
    pmm_region_t *regions = pmm_get_regions(&count);
    kmalloc_init(regions, count);
}

/**
 * frame_init - Legacy wrapper for PMM initialization
 */
void frame_init(void) {
    // Already handled by memory_init calling pmm_init
}

/**
 * frame_alloc - Legacy wrapper for pmm_alloc
 */
uint32_t frame_alloc(void) {
    return pmm_alloc();
}

/**
 * frame_free - Legacy wrapper for pmm_free
 */
void frame_free(uint32_t frame) {
    pmm_free(frame);
}

/**
 * print_memory_map - Legacy wrapper for heap map dump
 */
void print_memory_map(void) {
    print_heap_map();
}
