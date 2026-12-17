// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/mmio.h>
#include <arch/memlayout.h>
#include <arch/paging.h>
#include <kernel/panic.h>
#include <kernel/pmm.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/**
 * Device MMIO window (see arch/mmio.h).
 *
 * The window is carved by a bump allocator: mappings are permanent, so a
 * slice is never released.  The page tables are installed once by
 * mmio_init(); mmio_map() only writes PTEs.
 */

#define MMIO_PD_FIRST (MMIO_WINDOW_BASE >> 22)
#define MMIO_PD_COUNT (MMIO_WINDOW_SIZE >> 22) /* 32 x 4 MiB */

static bool mmio_ready;
static uint32_t mmio_used; /* bytes handed out of the window */

/* Bookkeeping only: names are string literals, valid forever. */
#define MMIO_MAX_ENTRIES 16
struct mmio_entry
{
    uint32_t virt;
    uint32_t pages;
    const char *name;
};
static struct mmio_entry mmio_entries[MMIO_MAX_ENTRIES];
static uint32_t mmio_entry_count;

void mmio_init(void)
{
    if (mmio_ready)
        return;

    uint32_t *dir = paging_current_dir();
    if (dir == NULL)
        panic("mmio: paging not initialized");

    for (uint32_t i = 0; i < MMIO_PD_COUNT; i++)
    {
        const uint32_t pd_idx = MMIO_PD_FIRST + i;

        if (dir[pd_idx] & PAGING_PAGE_PRESENT)
            panic("mmio: window page directory entry already present");

        const phys_addr_t pt_phys = pmm_alloc();
        if (pt_phys == 0)
            panic("mmio: no memory for window page tables");

        uint32_t *pt = (uint32_t *)phys_to_virt(pt_phys);
        memset(pt, 0, PMM_FRAME_SIZE);

        /* Kernel-only, writable: device registers, never user-accessible. */
        dir[pd_idx] =
            (uint32_t)pt_phys | PAGING_PAGE_PRESENT | PAGING_PAGE_RW;
    }

    mmio_used = 0;
    mmio_entry_count = 0;
    mmio_ready = true;
}

void *mmio_map(phys_addr_t phys, size_t len, const char *name)
{
    if (!mmio_ready || len == 0)
        return NULL;

    uint32_t *dir = paging_current_dir();
    if (dir == NULL)
        return NULL;

    /*
     * Work in 64 bits so a range ending at 4 GiB is rejected instead of
     * wrapping to zero.  Only 32-bit physical addresses exist on i386.
     */
    const uint64_t start = (uint64_t)phys & ~0xFFFULL;
    const uint64_t end = ((uint64_t)phys + (uint64_t)len + 0xFFFULL) & ~0xFFFULL;

    if (end <= start || end > 0x100000000ULL)
        return NULL;

    const uint64_t pages = (end - start) / PMM_FRAME_SIZE;
    if (pages == 0 ||
        pages * PMM_FRAME_SIZE > (uint64_t)(MMIO_WINDOW_SIZE - mmio_used))
        return NULL;

    const uint32_t virt_base = MMIO_WINDOW_BASE + mmio_used;

    /*
     * Verify the whole slot is free before writing a single PTE: a
     * half-applied mapping would leak address space on failure.
     */
    for (uint64_t i = 0; i < pages; i++)
    {
        const uint32_t vaddr = virt_base + (uint32_t)(i * PMM_FRAME_SIZE);
        const uint32_t pd_idx = vaddr >> 22;
        const uint32_t pt_idx = (vaddr >> 12) & 0x3FF;

        if (!(dir[pd_idx] & PAGING_PAGE_PRESENT))
            return NULL;

        const uint32_t *pt =
            (const uint32_t *)phys_to_virt(dir[pd_idx] & ~0xFFFu);
        if (pt[pt_idx] & PAGING_PAGE_PRESENT)
            return NULL; /* no double mapping */
    }

    for (uint64_t i = 0; i < pages; i++)
    {
        const uint32_t vaddr = virt_base + (uint32_t)(i * PMM_FRAME_SIZE);
        const uint32_t paddr = (uint32_t)(start + i * PMM_FRAME_SIZE);
        const uint32_t pd_idx = vaddr >> 22;
        const uint32_t pt_idx = (vaddr >> 12) & 0x3FF;

        uint32_t *pt = (uint32_t *)phys_to_virt(dir[pd_idx] & ~0xFFFu);

        /* Strong uncached (PCD|PWT) for device registers; never USER. */
        pt[pt_idx] = paddr | PAGING_PAGE_PRESENT | PAGING_PAGE_RW |
                     PAGING_PAGE_PCD | PAGING_PAGE_PWT;

        asm volatile("invlpg (%0)" ::"r"(vaddr) : "memory");
    }

    mmio_used += (uint32_t)(pages * PMM_FRAME_SIZE);

    if (mmio_entry_count < MMIO_MAX_ENTRIES)
    {
        mmio_entries[mmio_entry_count].virt = virt_base;
        mmio_entries[mmio_entry_count].pages = (uint32_t)pages;
        mmio_entries[mmio_entry_count].name = name;
        mmio_entry_count++;
    }

    return (void *)(uintptr_t)(virt_base + ((uint32_t)phys & 0xFFFu));
}
