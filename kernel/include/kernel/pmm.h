// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef PMM_H
#define PMM_H

#include <kernel/types.h>
#include <stdbool.h>

/* Some definitions here */
#define PMM_FRAME_SIZE     4096
#define PMM_POOL_SIZE      64
#define PMM_MAX_REGIONS    128
/*
 * Maximum number of bootloader-owned ranges reported by the Multiboot
 * layer (MBI, cmdline, mmap array, module descriptors + cmdlines,
 * boot loader name, ELF section headers). 64 leaves room for ~29
 * modules, which is far beyond what the initrd needs.
 */
#define PMM_MAX_RESERVED   64
/* Initial bitmap spans 1 GiB. Larger maps get dedicated frames at boot. */
#define PMM_BOOTSTRAP_SIZE (32u * 1024u)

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
    /* Address span above the managed limit, including any holes. */
    phys_addr_t unmanaged_bytes;
} pmm_stats_t;

/**
 * pmm_init - Initialize physical memory manager
 * 
 * @param pmm_mmap Pointer to the physical memory map for PMM init.
 * @returns
 * `void`: Initializes the PMM, carving out a pool of frames and preparing for allocation.
 * 
 * Parses the Multiboot memory map, reserves the kernel, bootloader data
 * and mmap gaps, and pre-allocates a small frame pool for early page
 * tables. RAM above the direct-map limit (DIRECT_MAP_LIMIT) is not
 * managed and is reported.
 */
void pmm_init(const boot_memmap_t *pmm_mmap);

/**
 * pmm_alloc - Allocate a 4KB physical frame
 * @returns
 * `phys_addr_t`: Physical address of the frame, or 0 on failure
 *
 * Allocates from the pre-reserved pool first, then from the frame
 * bitmap.  Returns 0 (never panics) when physical memory is exhausted;
 * frame 0 is the reserved null-pointer guard and is never returned.
 */
phys_addr_t pmm_alloc(void);

/**
 * pmm_alloc_contiguous - Allocate @num_frames consecutive frames
 * @returns true on success with *@out_addr set; false when no run of
 *          that length is free.
 */
bool pmm_alloc_contiguous(size_t num_frames, phys_addr_t *out_addr);

/**
 * pmm_free - Free a physical frame
 * @param frame Physical address of a frame previously returned by
 *              pmm_alloc() or within a pmm_alloc_contiguous() run
 * @returns true when the frame was freed; false when the request was
 *          refused (unaligned, out of managed range, null-guard frame or
 *          double free) and logged to the console.
 *
 * The bitmap is left unchanged on refusal, so a buggy caller cannot
 * corrupt accounting or free a frame it does not own.
 */
bool pmm_free(phys_addr_t frame);
phys_addr_t pmm_max_phys(void);

/**
 * pmm_managed_base - First physical address the PMM manages
 *
 * Bitmap frame N is managed_base + N * PMM_FRAME_SIZE.  Zero on i386
 * (RAM starts at 0); 0x80000000 on QEMU virt riscv64.  pmm_alloc() never
 * returns an address below this value.
 */
phys_addr_t pmm_managed_base(void);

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

#endif
