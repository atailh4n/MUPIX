#ifndef PMM_H
#define PMM_H

#include <kernel/types.h>
#include <stdbool.h>

/* Some definitions here */
#define PMM_FRAME_SIZE     4096
#define PMM_POOL_SIZE      64
#define PMM_MAX_REGIONS    32
#define PMM_BOOTSTRAP_SIZE 1024*32

/**
 * pmm_region_t - Defines a range of usable physical memory
 * @start: Physical start address
 * @end: Physical end address
 */
typedef struct pmm_region {
    phys_addr_t start;
    phys_addr_t end;
} pmm_region_t;

typedef struct boot_mem_region {
    phys_addr_t start;
    phys_addr_t end;
    bool usable;
} boot_mem_region_t;

typedef struct {
    const boot_mem_region_t *regions;
    size_t region_count;
} boot_memmap_t;

/**
 * pmm_init - Initialize physical memory manager
 * 
 * @param pmm_mmap Pointer to the physical memory map for PMM init.
 * @returns
 * `void`: Initializes the PMM, carving out a pool of frames and preparing for allocation.
 * 
 * Parses multiboot memory map, excludes kernel and bootloader regions,
 * and carves a 64-frame pool from the highest usable region.
 */
void pmm_init(const boot_memmap_t *pmm_mmap);

/**
 * pmm_alloc - Allocate a 4KB physical frame
 * @returns
 * `phys_addr_t`: Physical address of the frame, or 0 on failure
 * 
 * Attempts to allocate from the pre-reserved pool first, then falls back
 * to region list if exhausted.
 */
phys_addr_t pmm_alloc(void);

bool pmm_alloc_contiguous(size_t num_frames, phys_addr_t *out_addr);

/**
 * pmm_free - Free a physical frame
 * @param frame Physical address of the frame to free
 * 
 * Note: Currently implemented as a bump allocator, so free just
 * marks it (placeholder for future bitmap/stack allocator).
 */
void pmm_free(phys_addr_t frame);
phys_addr_t pmm_max_phys(void);
#endif
    