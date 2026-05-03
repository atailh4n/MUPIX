#include "kernel/pmm.h"
#include <arch/multiboot.h>
#include <kernel/panic.h>
#include <string.h>
#include <arch/vga.h>

/**
 * PMM Implementation - Physical Memory Manager
 *
 * The PMM manages physical memory frames (4KB). It uses a simple bump
 * allocator backed by regions discovered via Multiboot MMAP.
 *
 * To guarantee that critical boot-time allocations (like page tables)
 * always succeed, we carve a 64-frame pool from the highest usable
 * memory region during initialization.
 */

static pmm_region_t regions[MAX_REGIONS];
static int region_count = 0;
static uint32_t pool[PMM_POOL_SIZE];
static int pool_index = 0;

/* placement_end is calculated in paging_init to be the end of
   kernel, page tables, and multiboot structures. */
extern uint32_t placement_end;

static void pmm_exclude_region(uint32_t ex_start, uint32_t ex_end)
{
    for (int i = 0; i < region_count; i++)
    {
        uint32_t r_start = regions[i].start;
        uint32_t r_end = regions[i].end;

        // No overlap
        if (ex_end <= r_start || ex_start >= r_end)
            continue;

        // Full cover
        if (ex_start <= r_start && ex_end >= r_end)
        {
            for (int j = i; j < region_count - 1; j++)
            {
                regions[j] = regions[j + 1];
            }
            region_count--;
            i--;
            continue;
        }

        // Left cut
        if (ex_start <= r_start)
        {
            regions[i].start = ex_end;
            continue;
        }

        // Right cut
        if (ex_end >= r_end)
        {
            regions[i].end = ex_start;
            continue;
        }

        // Split
        if (region_count >= MAX_REGIONS)
            continue;

        pmm_region_t new_region = {ex_end, r_end};
        regions[i].end = ex_start;
        regions[region_count++] = new_region;
    }
}

/**
 * pmm_init - Initialize the PMM
 * @mbi_ptr: Pointer to multiboot info
 *
 * 1. Parses MMAP for usable RAM above 1MB.
 * 2. Excludes memory used by kernel/bootloader (0 to placement_end).
 * 3. Carves a high-memory pool for guaranteed early allocations.
 */
void pmm_init(void *mbi_ptr)
{
    multiboot_info_t *mbi = (multiboot_info_t *)mbi_ptr;

    if (!(mbi->flags & (1 << 6)))
    {
        panic("PMM: Multiboot memory map not provided by bootloader!");
    }

    mmap_entry_t *mmap = (mmap_entry_t *)mbi->mmap_addr;
    uint32_t mmap_end = mbi->mmap_addr + mbi->mmap_length;

    // Phase 1: Collect usable regions above 1MB
    while ((uint32_t)mmap < mmap_end && region_count < MAX_REGIONS)
    {
        // type 1 = Usable RAM
        if (mmap->type == 1 && mmap->addr >= 0x100000)
        {
            uint64_t start = (mmap->addr + 0xFFF) & ~0xFFF;
            uint64_t end = (mmap->addr + mmap->len) & ~0xFFF;

            // Cap to 32-bit address space
            if (start < 0xFFFFFFFFULL && start < end)
            {
                if (end > 0xFFFFFFFFULL)
                    end = 0xFFFFFFFFULL & ~0xFFF;

                regions[region_count].start = (uint32_t)start;
                regions[region_count].end = (uint32_t)end;
                region_count++;
            }
        }
        // Move to next entry: mmap->size doesn't include the size field itself
        mmap = (mmap_entry_t *)((uint32_t)mmap + mmap->size + sizeof(mmap->size));
    }

    // Phase 2: Exclude reserved areas
    // Strictly exclude everything from 0 up to placement_end
    pmm_exclude_region(0, placement_end);

    // Also exclude multiboot structures explicitly if not covered by placement_end
    if (mbi->flags & (1 << 2))
    {
        // Cmdline
        const char *cmdline = (const char *)mbi->cmdline;
        pmm_exclude_region(mbi->cmdline, mbi->cmdline + strlen(cmdline) + 1);
    }
    pmm_exclude_region(mbi->mmap_addr, mbi->mmap_addr + mbi->mmap_length);

    if (region_count == 0)
    {
        panic("PMM: No usable memory regions after exclusions!");
    }

    // Phase 3: Carve the 64-frame pool from the highest-address region
    // High memory is less likely to be needed for identity mapping or ISA DMA
    int highest_idx = 0;
    for (int i = 1; i < region_count; i++)
    {
        if (regions[i].start > regions[highest_idx].start)
        {
            highest_idx = i;
        }
    }

    pmm_region_t *hr = &regions[highest_idx];
    for (int i = 0; i < PMM_POOL_SIZE; i++)
    {
        if (hr->end - hr->start < PMM_FRAME_SIZE)
        {
            panic("PMM: Highest memory region too small for reservation pool!");
        }
        hr->end -= PMM_FRAME_SIZE;
        pool[pool_index++] = hr->end;
    }
    kprint("[OK] PMM init", GREEN, 1);
}

/**
 * pmm_alloc - Allocate a physical frame
 *
 * Returns a 4KB aligned physical address.
 * Priority: Pool first, then bump-allocate from regions.
 */
uint32_t pmm_alloc(void)
{
    // Check pool first - these are guaranteed to be available
    if (pool_index > 0)
    {
        return pool[--pool_index];
    }

    // Fallback to bump-allocating from the first available region
    for (int i = 0; i < region_count; i++)
    {
        if (regions[i].start + PMM_FRAME_SIZE <= regions[i].end)
        {
            uint32_t frame = regions[i].start;
            regions[i].start += PMM_FRAME_SIZE;
            return frame;
        }
    }

    panic("PMM: Physical memory exhausted (Out of Memory)");
    return 0;
}

/**
 * pmm_free - Return a frame to the manager
 *
 * Currently a no-op as the PMM uses a bump allocator.
 * Future implementation should use a bitmap or stack.
 */
void pmm_free(uint32_t frame)
{
    (void)frame;
}

/**
 * pmm_get_regions - Return remaining memory regions
 * Used by kmalloc to build the heap.
 */
pmm_region_t *pmm_get_regions(int *count)
{
    *count = region_count;
    return regions;
}
