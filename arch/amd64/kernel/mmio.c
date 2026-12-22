// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/mmio.h>
#include <arch/memlayout.h>
#include <arch/paging.h>
#include <arch/spinlock.h>
#include <kernel/panic.h>
#include <kernel/pmm.h>
#include <stdbool.h>
#include <stdint.h>

static bool mmio_ready;
static uint64_t mmio_used;
static spinlock_t mmio_lock = SPINLOCK_INIT;

void mmio_init(void)
{
    mmio_used = 0;
    mmio_ready = true;
}

void *mmio_map(phys_addr_t phys, size_t len, const char *name)
{
    (void)name;
    if (!mmio_ready || len == 0)
        return NULL;

    const uint64_t start = (uint64_t)phys & ~0xFFFULL;
    if ((uint64_t)len > ~0ULL - (uint64_t)phys - 0xFFFULL)
        return NULL;
    const uint64_t end = ((uint64_t)phys + (uint64_t)len + 0xFFFULL) & ~0xFFFULL;
    if (end <= start)
        return NULL;

    const uint64_t span = end - start;
    const uint64_t pages = span / PMM_FRAME_SIZE;

    spin_lock(&mmio_lock);
    if (span > MMIO_WINDOW_SIZE - mmio_used)
    {
        spin_unlock(&mmio_lock);
        return NULL;
    }

    const uint64_t virt_base = MMIO_WINDOW_BASE + mmio_used;
    const uint64_t pte_flags = PTE_PRESENT | PTE_RW | PTE_PCD | PTE_PWT |
                               (paging_nx_enabled() ? PTE_NX : 0ULL);

    for (uint64_t i = 0; i < pages; i++)
    {
        if (paging_map_kernel_page(virt_base + i * PMM_FRAME_SIZE,
                                   start + i * PMM_FRAME_SIZE, pte_flags) < 0)
        {
            for (uint64_t j = 0; j < i; j++)
                paging_unmap_kernel_page(virt_base + j * PMM_FRAME_SIZE);
            spin_unlock(&mmio_lock);
            return NULL;
        }
    }

    mmio_used += span;
    spin_unlock(&mmio_lock);

    return (void *)(uintptr_t)(virt_base + ((uint64_t)phys & 0xFFFULL));
}

void mmio_unmap(void *ptr, size_t len)
{
    if (!mmio_ready || !ptr || len == 0)
        return;

    const uint64_t va = (uint64_t)(uintptr_t)ptr;
    if (va < MMIO_WINDOW_BASE || va >= MMIO_WINDOW_BASE + MMIO_WINDOW_SIZE)
        return;

    const uint64_t start = va & ~0xFFFULL;
    if ((uint64_t)len > ~0ULL - va - 0xFFFULL)
        return;
    const uint64_t end = (va + (uint64_t)len + 0xFFFULL) & ~0xFFFULL;
    if (end <= start || end > MMIO_WINDOW_BASE + MMIO_WINDOW_SIZE)
        return;

    const uint64_t span = end - start;
    const uint64_t pages = span / PMM_FRAME_SIZE;

    spin_lock(&mmio_lock);
    for (uint64_t i = 0; i < pages; i++)
        paging_unmap_kernel_page(start + i * PMM_FRAME_SIZE);
    /* Reclaim bump cursor when unmapping the most recent allocation (LIFO). */
    if (end == MMIO_WINDOW_BASE + mmio_used)
        mmio_used = start - MMIO_WINDOW_BASE;
    spin_unlock(&mmio_lock);
}
