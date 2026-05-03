#ifndef PMM_H
#define PMM_H

#include <stdint.h>
#include <stddef.h>

/* Page flags */
#define PAGE_PRESENT 0x1
#define PAGE_RW      0x2
#define PAGE_USER    0x4

#define PMM_FRAME_SIZE 4096
#define PMM_POOL_SIZE  64
#define MAX_REGIONS    32

/**
 * pmm_region_t - Defines a range of usable physical memory
 * @start: Physical start address
 * @end: Physical end address
 */
typedef struct pmm_region {
    uint32_t start;
    uint32_t end;
} pmm_region_t;

/**
 * pmm_init - Initialize physical memory manager
 * @mbi: Pointer to multiboot info structure
 * 
 * Parses multiboot memory map, excludes kernel and bootloader regions,
 * and carves a 64-frame pool from the highest usable region.
 */
void pmm_init(void *mbi);

/**
 * pmm_alloc - Allocate a 4KB physical frame
 * @return: Physical address of the frame, or 0 on failure
 * 
 * Attempts to allocate from the pre-reserved pool first, then falls back
 * to region list if exhausted.
 */
uint32_t pmm_alloc(void);

/**
 * pmm_free - Free a physical frame
 * @frame: Physical address of the frame to free
 * 
 * Note: Currently implemented as a bump allocator, so free just
 * marks it (placeholder for future bitmap/stack allocator).
 */
void pmm_free(uint32_t frame);

/**
 * pmm_get_regions - Get the list of memory regions
 * @count: Pointer to store the number of regions
 * @return: Array of pmm_region_t
 */
pmm_region_t* pmm_get_regions(int *count);

#endif
