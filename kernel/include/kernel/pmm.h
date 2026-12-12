#ifndef PMM_H
#define PMM_H

#include <kernel/types.h>
#include <stdbool.h>

/* Some definitions here */
#define PMM_FRAME_SIZE     4096
#define PMM_POOL_SIZE      64
#define PMM_MAX_REGIONS    32
/*
 * Maximum number of bootloader-owned ranges reported by the Multiboot
 * layer (MBI, cmdline, mmap array, module descriptors + cmdlines,
 * boot loader name, ELF section headers). 64 leaves room for ~29
 * modules, which is far beyond what the initrd needs.
 */
#define PMM_MAX_RESERVED   64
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

/**
 * pmm_reserved_region_t - A half-open physical range that must never be
 * handed out by the PMM, derived from bootloader data (MBI, mmap, modules).
 */
typedef struct pmm_reserved_region {
    phys_addr_t start;
    phys_addr_t end;    /* exclusive */
} pmm_reserved_region_t;

typedef struct {
    const boot_mem_region_t *regions;
    size_t region_count;
    const pmm_reserved_region_t *reserved;
    size_t reserved_count;
} boot_memmap_t;

/**
 * pmm_stats_t - Snapshot of frame accounting
 */
typedef struct pmm_stats {
    size_t total_frames;
    size_t used_frames;
    size_t free_frames;
} pmm_stats_t;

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

/**
 * pmm_mark_used - Reserve a physical range in the frame bitmap
 * @param addr Physical start address (need not be page aligned)
 * @param len  Length in bytes
 *
 * Every frame touched by [addr, addr+len) is marked used. The range is
 * clamped to the managed physical range; nothing is ever written past
 * the bitmap.
 */
void pmm_mark_used(phys_addr_t addr, size_t len);

/**
 * pmm_total_frames - Number of frames the PMM manages
 */
size_t pmm_total_frames(void);

/**
 * pmm_free_frames - Number of currently allocatable frames
 */
size_t pmm_free_frames(void);

/**
 * pmm_get_stats - Total/used/free frame counts in one call
 */
pmm_stats_t pmm_get_stats(void);

/**
 * pmm_bitmap_phys - Physical address where the frame bitmap was placed
 *
 * Recorded during pmm_init(). After pmm_bitmap_move() the live bitmap
 * lives elsewhere; this still reports the bootstrap placement.
 */
phys_addr_t pmm_bitmap_phys(void);

/**
 * pmm_bitmap_size - Size of the frame bitmap in bytes
 */
size_t pmm_bitmap_size(void);

#endif
    