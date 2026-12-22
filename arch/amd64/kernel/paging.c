// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/paging.h>
#include <arch/apic.h>
#include <arch/lapic.h>
#include <arch/memlayout.h>
#include <arch/mmio.h>
#include <arch/percpu.h>
#include <arch/spinlock.h>
#include <kernel/panic.h>
#include <kernel/pmm.h>
#include <string.h>

#define PAGE_SIZE 4096ULL
#define PAGE_2M   (2ULL * 1024ULL * 1024ULL)

/* A non-present PROT_NONE leaf still owns a frame. Check OCCUPIED for
 * lifetime operations and PRESENT only for actual memory access. */
#define PTE_PROT_NONE (1ULL << 9)
#define PTE_OCCUPIED (PTE_PRESENT | PTE_PROT_NONE)

#define PML4_IDX(va) (((va) >> 39) & 0x1FFULL)
#define PDPT_IDX(va) (((va) >> 30) & 0x1FFULL)
#define PD_IDX(va)   (((va) >> 21) & 0x1FFULL)
#define PT_IDX(va)   (((va) >> 12) & 0x1FFULL)

static phys_addr_t kernel_pml4_phys;
static phys_addr_t boot_pml4_phys;
static bool nx_enabled = true;
static uint64_t direct_map_end;

/* Each CPU acknowledges a generation only after a full local flush.
 * A later generation includes all prior PTE stores. No sender lock. */
static uint64_t tlb_generation;
static uint64_t tlb_seen[MAX_CPUS];

uint64_t paging_direct_map_end(void)
{
    return direct_map_end;
}

void paging_enable_nx(bool supported)
{
    nx_enabled = supported;
}

bool paging_nx_enabled(void)
{
    return nx_enabled;
}

static inline uint64_t nx_mask(void)
{
    return nx_enabled ? PTE_NX : 0ULL;
}

static inline void write_cr3(phys_addr_t p)
{
    __asm__ volatile("mov %0, %%cr3" : : "r"((uint64_t)p) : "memory");
}

static inline uint64_t read_cr3(void)
{
    uint64_t v;
    __asm__ volatile("mov %%cr3, %0" : "=r"(v));
    return v;
}

static inline void invlpg(uint64_t va)
{
    __asm__ volatile("invlpg (%0)" : : "r"(va) : "memory");
}

/* Called with local interrupts disabled, including from the IPI gate. */
void paging_tlb_ipi_handler(void)
{
    uint64_t generation = __atomic_load_n(&tlb_generation, __ATOMIC_ACQUIRE);
    write_cr3(read_cr3());
    __atomic_store_n(&tlb_seen[this_cpu()->index], generation, __ATOMIC_RELEASE);
}

void paging_tlb_shootdown(void)
{
    if (!apic_enabled() || cpu_count() <= 1)
    {
        write_cr3(read_cr3());
        return;
    }

    const uint32_t irq = irq_disable_save();
    const uint32_t self = this_cpu()->index;
    const uint64_t target = __atomic_add_fetch(&tlb_generation, 1, __ATOMIC_ACQ_REL);
    paging_tlb_ipi_handler();
    if (lapic_send_ipi_all_others(LAPIC_TLB_IPI_VECTOR) != 0)
        panic("TLB: failed to send shootdown IPI");

    for (uint32_t i = 0; i < cpu_count(); i++)
    {
        if (i == self || !__atomic_load_n(&cpus[i].online, __ATOMIC_ACQUIRE))
            continue;

        for (uint32_t spins = 0;
             __atomic_load_n(&tlb_seen[i], __ATOMIC_ACQUIRE) < target; spins++)
        {
            /* Simultaneous senders cannot take IPIs while IRQs are off.
             * Service their requests here even if the hardware coalesces IPIs. */
            if (__atomic_load_n(&tlb_generation, __ATOMIC_ACQUIRE) !=
                __atomic_load_n(&tlb_seen[self], __ATOMIC_RELAXED))
                paging_tlb_ipi_handler();
            if (spins == 50000000u)
                panic("TLB: missing shootdown acknowledgement");
            cpu_relax();
        }
    }
    irq_restore(irq);
}

static uint64_t *alloc_zero_table(phys_addr_t *phys_out)
{
    phys_addr_t p = pmm_alloc();
    if (!p)
        return NULL;
    if (!direct_map_end && p >= BOOT_DIRECT_MAP_LIMIT)
        panic("paging_init: page table outside boot direct map");
    uint64_t *v = (uint64_t *)phys_to_virt(p);
    memset(v, 0, PAGE_SIZE);
    *phys_out = p;
    return v;
}

/* Walk or allocate intermediate page table for @dir. */
static uint64_t *get_or_alloc_table(uint64_t *parent, uint64_t idx,
                                    uint64_t mid_flags)
{
    uint64_t entry = parent[idx];
    if (entry & PTE_PRESENT)
    {
        if (entry & PTE_PS)
            return NULL; /* cannot descend into a 2M/1G huge page */
        if ((mid_flags & PTE_USER) && !(entry & PTE_USER))
            parent[idx] |= PTE_USER;
        return (uint64_t *)phys_to_virt(entry & PTE_ADDR_MASK);
    }

    phys_addr_t phys = 0;
    uint64_t *tbl = alloc_zero_table(&phys);
    if (!tbl)
        return NULL;
    parent[idx] = (uint64_t)phys | PTE_PRESENT | PTE_RW | mid_flags;
    return tbl;
}

static uint64_t *walk_pte(uint64_t *pml4, uint64_t va)
{
    uint64_t e = pml4[PML4_IDX(va)];
    if (!(e & PTE_PRESENT) || (e & PTE_PS))
        return NULL;
    uint64_t *pdpt = (uint64_t *)phys_to_virt(e & PTE_ADDR_MASK);

    e = pdpt[PDPT_IDX(va)];
    if (!(e & PTE_PRESENT) || (e & PTE_PS))
        return NULL;
    uint64_t *pd = (uint64_t *)phys_to_virt(e & PTE_ADDR_MASK);

    e = pd[PD_IDX(va)];
    if (!(e & PTE_PRESENT) || (e & PTE_PS))
        return NULL;
    uint64_t *pt = (uint64_t *)phys_to_virt(e & PTE_ADDR_MASK);
    return &pt[PT_IDX(va)];
}

int paging_map_kernel_page(uint64_t vaddr, uint64_t paddr, uint64_t pte_flags)
{
    uint64_t *pml4 = (uint64_t *)phys_to_virt(kernel_pml4_phys);
    uint64_t *pdpt = get_or_alloc_table(pml4, PML4_IDX(vaddr), 0);
    if (!pdpt)
        return -1;
    uint64_t *pd = get_or_alloc_table(pdpt, PDPT_IDX(vaddr), 0);
    if (!pd)
        return -1;
    uint64_t *pt = get_or_alloc_table(pd, PD_IDX(vaddr), 0);
    if (!pt)
        return -1;

    pt[PT_IDX(vaddr)] = (paddr & PTE_ADDR_MASK) | pte_flags;
    invlpg(vaddr);
    return 0;
}

void paging_unmap_kernel_page(uint64_t vaddr)
{
    uint64_t *pml4 = (uint64_t *)phys_to_virt(kernel_pml4_phys);
    uint64_t *pte = walk_pte(pml4, vaddr);
    if (pte && (*pte & PTE_PRESENT))
    {
        *pte = 0;
        invlpg(vaddr);
    }
}

void paging_init(const boot_memmap_t *memmap)
{
    boot_pml4_phys = (phys_addr_t)(read_cr3() & PTE_ADDR_MASK);

    uint64_t max_phys = BOOT_DIRECT_MAP_LIMIT;
    if (memmap)
    {
        for (size_t i = 0; i < memmap->region_count; i++)
        {
            uint64_t end = (uint64_t)memmap->regions[i].end;
            if (end > max_phys)
                max_phys = end;
        }
    }
    if (max_phys > DIRECT_MAP_LIMIT)
        max_phys = DIRECT_MAP_LIMIT;
    max_phys = (max_phys + PAGE_2M - 1) & ~(PAGE_2M - 1);

    uint64_t *pml4 = alloc_zero_table(&kernel_pml4_phys);
    if (!pml4)
        panic("paging_init: failed to allocate low kernel PML4");

    /* 1. Direct map [0, max_phys) at DIRECT_MAP_BASE (PML4[272]) using 2 MiB pages. */
    uint64_t *dm_pdpt = get_or_alloc_table(pml4, PML4_IDX(DIRECT_MAP_BASE), 0);
    if (!dm_pdpt)
        panic("paging_init: OOM for direct-map PDPT");

    for (uint64_t pa = 0; pa < max_phys; pa += PAGE_2M)
    {
        uint64_t va = DIRECT_MAP_BASE + pa;
        uint64_t *pd = get_or_alloc_table(dm_pdpt, PDPT_IDX(va), 0);
        if (!pd)
            panic("paging_init: OOM for direct-map PD");
        pd[PD_IDX(va)] = pa | PTE_PRESENT | PTE_RW | PTE_PS | nx_mask();
    }

    /*
     * 2. Higher-half kernel image at KERNEL_VIRT_BASE + phys (PML4[511]) with
     *    strict 4 KiB per-section W^X permissions:
     *      .boot        : RWX (contains 32->64 trampoline)
     *      .text        : R + X (read-only executable)
     *      .rodata      : R + NX (read-only non-executable)
     *      .data / .bss : R + W + NX
     */
    const uint64_t k_boot_start = KERNEL_PHYS_BASE;
    const uint64_t k_text_start = virt_to_phys(&__kernel_text_start);
    const uint64_t k_text_end = virt_to_phys(&__kernel_text_end);
    const uint64_t k_ro_end = virt_to_phys(&__kernel_rodata_end);
    const uint64_t k_end = virt_to_phys(&__kernel_end);

    for (uint64_t pa = k_boot_start; pa < k_end; pa += PAGE_SIZE)
    {
        uint64_t flags = PTE_PRESENT;
        if (pa < k_text_start)
            flags |= PTE_RW; /* .boot */
        else if (pa < k_text_end)
            flags |= 0; /* .text: R+X */
        else if (pa < k_ro_end)
            flags |= nx_mask(); /* .rodata: R+NX */
        else
            flags |= PTE_RW | nx_mask(); /* .data/.bss: RW+NX */

        if (paging_map_kernel_page(KERNEL_VIRT_BASE + pa, pa, flags) < 0)
            panic("paging_init: OOM mapping kernel image");
    }

    /*
     * 3. Identity-map the low 2 MiB (supervisor-only) in kernel_pml4[0] so
     *    SMP AP trampoline at 0x8000 can enable paging cleanly.  User PML4s
     *    only copy PML4[256..511] so Ring 3 never sees this identity mapping.
     */
    {
        uint64_t *id_pdpt = get_or_alloc_table(pml4, 0, 0);
        uint64_t *id_pd = id_pdpt ? get_or_alloc_table(id_pdpt, 0, 0) : NULL;
        if (!id_pd)
            panic("paging_init: OOM for low identity map");
        id_pd[0] = 0ULL | PTE_PRESENT | PTE_RW | PTE_PS;
    }

    /*
     * 4. Pre-allocate the PDPT for MMIO_WINDOW_BASE (PML4[384]) so every user
     *    address space shares it automatically through PML4[256..511].
     */
    if (!get_or_alloc_table(pml4, PML4_IDX(MMIO_WINDOW_BASE), 0))
        panic("paging_init: OOM for MMIO PDPT");

    /* Switch BSP to the permanent kernel PML4. */
    cpus[0].page_dir = pml4;
    cpus[0].page_dir_phys = kernel_pml4_phys;
    write_cr3(kernel_pml4_phys);
    direct_map_end = max_phys;
}

uint64_t *paging_current_dir(void)
{
    return this_cpu()->page_dir;
}

phys_addr_t paging_current_dir_phys(void)
{
    return this_cpu()->page_dir_phys;
}

phys_addr_t paging_kernel_dir_phys(void)
{
    return kernel_pml4_phys;
}

phys_addr_t paging_boot_dir_phys(void)
{
    return boot_pml4_phys;
}

void paging_switch(phys_addr_t dir_phys)
{
    struct cpu *c = this_cpu();
    const phys_addr_t target = dir_phys ? dir_phys : kernel_pml4_phys;

    if (c->page_dir_phys == target)
        return;

    c->page_dir_phys = target;
    c->page_dir = (uint64_t *)phys_to_virt(target);
    write_cr3(target);
}

phys_addr_t paging_create_user_dir(void)
{
    phys_addr_t phys = 0;
    uint64_t *pml4 = alloc_zero_table(&phys);
    if (!pml4)
        return 0;

    /* Share the entire upper kernel half (PML4[256..511]). */
    const uint64_t *kpml4 = (const uint64_t *)phys_to_virt(kernel_pml4_phys);
    memcpy(pml4 + 256, kpml4 + 256, 256 * sizeof(uint64_t));
    return phys;
}

static uint64_t user_flags_to_pte(uint64_t flags)
{
    if (!(flags & (PAGING_PAGE_R | PAGING_PAGE_W | PAGING_PAGE_X)))
        return PTE_PROT_NONE;
    uint64_t pte = PTE_PRESENT | PTE_USER;
    if (flags & PAGING_PAGE_W)
        pte |= PTE_RW;
    if (!(flags & PAGING_PAGE_X))
        pte |= nx_mask();
    if (flags & PAGING_PAGE_UNCACHED)
        pte |= PTE_PCD | PTE_PWT;
    return pte;
}

int map_user_page(uint64_t vaddr, uint64_t paddr, uint64_t flags)
{
    if ((vaddr & (PAGE_SIZE - 1)) != 0 || (paddr & (PAGE_SIZE - 1)) != 0)
        return -1;
    if (vaddr == 0 || vaddr >= USER_TOP)
        return -1;

    uint64_t *pml4 = paging_current_dir();
    if (!pml4)
        return -1;

    uint64_t *pdpt = get_or_alloc_table(pml4, PML4_IDX(vaddr), PTE_USER);
    if (!pdpt)
        return -1;
    uint64_t *pd = get_or_alloc_table(pdpt, PDPT_IDX(vaddr), PTE_USER);
    if (!pd)
        return -1;
    uint64_t *pt = get_or_alloc_table(pd, PD_IDX(vaddr), PTE_USER);
    if (!pt)
        return -1;

    if (pt[PT_IDX(vaddr)] & PTE_OCCUPIED)
        return -1;

    pt[PT_IDX(vaddr)] = (paddr & PTE_ADDR_MASK) | user_flags_to_pte(flags);
    invlpg(vaddr);
    return 0;
}

static int map_user_page_in(uint64_t *pml4, uint64_t vaddr, uint64_t paddr,
                            uint64_t pte_flags)
{
    uint64_t *pdpt = get_or_alloc_table(pml4, PML4_IDX(vaddr), PTE_USER);
    if (!pdpt)
        return -1;
    uint64_t *pd = get_or_alloc_table(pdpt, PDPT_IDX(vaddr), PTE_USER);
    if (!pd)
        return -1;
    uint64_t *pt = get_or_alloc_table(pd, PD_IDX(vaddr), PTE_USER);
    if (!pt)
        return -1;

    pt[PT_IDX(vaddr)] = (paddr & PTE_ADDR_MASK) | pte_flags;
    return 0;
}

/* Free all user page tables and frames below PML4[256], then @dir_phys. */
void paging_destroy_dir(phys_addr_t dir_phys)
{
    if (dir_phys == 0 || dir_phys == kernel_pml4_phys)
        return;
    if (this_cpu()->page_dir_phys == dir_phys)
        return;

    uint64_t *pml4 = (uint64_t *)phys_to_virt(dir_phys);
    for (uint64_t i4 = 0; i4 < 256; i4++)
    {
        if (!(pml4[i4] & PTE_PRESENT))
            continue;
        phys_addr_t pdpt_pa = pml4[i4] & PTE_ADDR_MASK;
        uint64_t *pdpt = (uint64_t *)phys_to_virt(pdpt_pa);

        for (uint64_t i3 = 0; i3 < 512; i3++)
        {
            if (!(pdpt[i3] & PTE_PRESENT) || (pdpt[i3] & PTE_PS))
                continue;
            phys_addr_t pd_pa = pdpt[i3] & PTE_ADDR_MASK;
            uint64_t *pd = (uint64_t *)phys_to_virt(pd_pa);

            for (uint64_t i2 = 0; i2 < 512; i2++)
            {
                if (!(pd[i2] & PTE_PRESENT) || (pd[i2] & PTE_PS))
                    continue;
                phys_addr_t pt_pa = pd[i2] & PTE_ADDR_MASK;
                uint64_t *pt = (uint64_t *)phys_to_virt(pt_pa);

                for (uint64_t i1 = 0; i1 < 512; i1++)
                {
                    if (pt[i1] & PTE_OCCUPIED)
                        pmm_free(pt[i1] & PTE_ADDR_MASK);
                }
                pmm_free(pt_pa);
            }
            pmm_free(pd_pa);
        }
        pmm_free(pdpt_pa);
    }

    pmm_free(dir_phys);
}

/* VMA-aware fork address-space clone (mirrors riscv64/i386 semantics). */
phys_addr_t paging_clone_dir(phys_addr_t src_phys, const vma_t *src_vmas)
{
    const phys_addr_t src_pa = src_phys ? src_phys : kernel_pml4_phys;
    phys_addr_t dst_pa = paging_create_user_dir();
    if (!dst_pa)
        return 0;

    const uint64_t *src_pml4 = (const uint64_t *)phys_to_virt(src_pa);
    uint64_t *dst_pml4 = (uint64_t *)phys_to_virt(dst_pa);

    for (uint64_t i4 = 0; i4 < 256; i4++)
    {
        if (!(src_pml4[i4] & PTE_PRESENT))
            continue;
        const uint64_t *src_pdpt =
            (const uint64_t *)phys_to_virt(src_pml4[i4] & PTE_ADDR_MASK);

        for (uint64_t i3 = 0; i3 < 512; i3++)
        {
            if (!(src_pdpt[i3] & PTE_PRESENT) || (src_pdpt[i3] & PTE_PS))
                continue;
            const uint64_t *src_pd =
                (const uint64_t *)phys_to_virt(src_pdpt[i3] & PTE_ADDR_MASK);

            for (uint64_t i2 = 0; i2 < 512; i2++)
            {
                if (!(src_pd[i2] & PTE_PRESENT) || (src_pd[i2] & PTE_PS))
                    continue;
                const uint64_t *src_pt =
                    (const uint64_t *)phys_to_virt(src_pd[i2] & PTE_ADDR_MASK);

                for (uint64_t i1 = 0; i1 < 512; i1++)
                {
                    const uint64_t pte = src_pt[i1];
                    if (!(pte & PTE_OCCUPIED))
                        continue;

                    const uint64_t va = (i4 << 39) | (i3 << 30) |
                                        (i2 << 21) | (i1 << 12);
                    const phys_addr_t frame = pte & PTE_ADDR_MASK;
                    const uint64_t flags = pte & ~PTE_ADDR_MASK;
                    /* Only private leaves belong to the child's page tables.
                     * Object-backed mappings must be explicitly mapped again. */
                    if (vma_addr_skip_fork(src_vmas, (uintptr_t)va))
                        continue;

                    phys_addr_t copy = pmm_alloc();
                    if (!copy)
                    {
                        paging_destroy_dir(dst_pa);
                        return 0;
                    }
                    memcpy(phys_to_virt(copy), phys_to_virt(frame), PAGE_SIZE);
                    if (map_user_page_in(dst_pml4, va, copy, flags) < 0)
                    {
                        pmm_free(copy);
                        paging_destroy_dir(dst_pa);
                        return 0;
                    }
                }
            }
        }
    }

    return dst_pa;
}

bool paging_user_range_in_bounds(uintptr_t addr, size_t len)
{
    if (len == 0)
        return true;
    if ((uint64_t)addr >= USER_TOP)
        return false;
    return (uint64_t)len <= USER_TOP - (uint64_t)addr;
}

bool paging_user_range_ok(uintptr_t addr, size_t len, bool write)
{
    if (len == 0)
        return true;
    if (!paging_user_range_in_bounds(addr, len))
        return false;

    uint64_t *pml4 = paging_current_dir();
    if (!pml4)
        return false;

    const uint64_t start = (uint64_t)addr & ~(PAGE_SIZE - 1);
    const uint64_t end = ((uint64_t)addr + (uint64_t)len - 1) & ~(PAGE_SIZE - 1);

    for (uint64_t va = start;; va += PAGE_SIZE)
    {
        uint64_t *pte = walk_pte(pml4, va);
        if (!pte || !(*pte & PTE_PRESENT) || !(*pte & PTE_USER))
            return false;
        if (write && !(*pte & PTE_RW))
            return false;
        if (va == end)
            break;
    }
    return true;
}

bool paging_user_page_phys(uintptr_t vaddr, phys_addr_t *paddr)
{
    if (!paddr || (uint64_t)vaddr >= USER_TOP)
        return false;

    uint64_t *pml4 = paging_current_dir();
    if (!pml4)
        return false;

    uint64_t *pte = walk_pte(pml4, (uint64_t)vaddr);
    if (!pte || !(*pte & PTE_PRESENT) || !(*pte & PTE_USER))
        return false;

    *paddr = (*pte & PTE_ADDR_MASK) | ((uint64_t)vaddr & (PAGE_SIZE - 1));
    return true;
}

uint64_t paging_user_rss(phys_addr_t dir_phys)
{
    uint64_t pages = 0;

    if (!dir_phys)
        return 0;

    const uint64_t *pml4 = (const uint64_t *)phys_to_virt(dir_phys);
    /* Entries 256..511 are the shared kernel half: never user pages. */
    for (uint32_t i4 = 0; i4 < 256; i4++)
    {
        const uint64_t e4 = pml4[i4];

        if (!(e4 & PTE_PRESENT) || !(e4 & PTE_USER))
            continue;
        const uint64_t *pdpt = (const uint64_t *)phys_to_virt(e4 & PTE_ADDR_MASK);
        for (uint32_t i3 = 0; i3 < 512; i3++)
        {
            const uint64_t e3 = pdpt[i3];

            if (!(e3 & PTE_PRESENT) || !(e3 & PTE_USER))
                continue;
            if (e3 & PTE_PS) /* 1 GiB leaf */
            {
                pages += 512u * 512u;
                continue;
            }
            const uint64_t *pd = (const uint64_t *)phys_to_virt(e3 & PTE_ADDR_MASK);
            for (uint32_t i2 = 0; i2 < 512; i2++)
            {
                const uint64_t e2 = pd[i2];

                if (!(e2 & PTE_PRESENT) || !(e2 & PTE_USER))
                    continue;
                if (e2 & PTE_PS) /* 2 MiB leaf */
                {
                    pages += 512u;
                    continue;
                }
                const uint64_t *pt =
                    (const uint64_t *)phys_to_virt(e2 & PTE_ADDR_MASK);
                for (uint32_t i1 = 0; i1 < 512; i1++)
                    if ((pt[i1] & PTE_PRESENT) && (pt[i1] & PTE_USER))
                        pages++;
            }
        }
    }
    return pages * 4096u;
}

bool paging_user_range_free(uintptr_t addr, size_t len)
{
    if (len == 0)
        return true;
    if (!paging_user_range_in_bounds(addr, len))
        return false;

    uint64_t *pml4 = paging_current_dir();
    if (!pml4)
        return false;

    const uint64_t start = (uint64_t)addr & ~(PAGE_SIZE - 1);
    const uint64_t end = ((uint64_t)addr + (uint64_t)len - 1) & ~(PAGE_SIZE - 1);

    for (uint64_t va = start;; va += PAGE_SIZE)
    {
        uint64_t *pte = walk_pte(pml4, va);
        if (pte && (*pte & PTE_OCCUPIED))
            return false;
        if (va == end)
            break;
    }
    return true;
}

static void unmap_range_impl(phys_addr_t dir_phys, uintptr_t vaddr, size_t len,
                             bool free_frames)
{
    if (len == 0 || !paging_user_range_in_bounds(vaddr, len))
        return;

    const phys_addr_t pa = dir_phys ? dir_phys : paging_current_dir_phys();
    if (!pa || pa == kernel_pml4_phys)
        return;

    uint64_t *pml4 = (uint64_t *)phys_to_virt(pa);
    const uint64_t start = (uint64_t)vaddr & ~(PAGE_SIZE - 1);
    const uint64_t end = ((uint64_t)vaddr + (uint64_t)len + PAGE_SIZE - 1) &
                         ~(PAGE_SIZE - 1);

    /*
     * Strict SMP teardown order: clear PTEs first, shoot down TLBs on all
     * CPUs, and ONLY THEN return frames to the PMM.  Process in small batches
     * so we never need dynamic allocation during unmap.
     */
    phys_addr_t batch[64];
    size_t batch_count = 0;
    bool unmapped_any = false;

    for (uint64_t va = start; va < end; va += PAGE_SIZE)
    {
        uint64_t *pte = walk_pte(pml4, va);
        if (!pte || !(*pte & PTE_OCCUPIED))
            continue;

        const phys_addr_t frame = *pte & PTE_ADDR_MASK;
        *pte = 0;
        unmapped_any = true;

        if (free_frames)
        {
            batch[batch_count++] = frame;
            if (batch_count == 64)
            {
                paging_tlb_shootdown();
                for (size_t i = 0; i < batch_count; i++)
                    pmm_free(batch[i]);
                batch_count = 0;
                unmapped_any = false;
            }
        }
    }

    if (unmapped_any || batch_count > 0)
    {
        paging_tlb_shootdown();
        for (size_t i = 0; i < batch_count; i++)
            pmm_free(batch[i]);
    }
}

void paging_user_unmap_range(phys_addr_t dir_phys, uintptr_t vaddr, size_t len)
{
    unmap_range_impl(dir_phys, vaddr, len, false);
}

void paging_user_unmap_range_free(phys_addr_t dir_phys, uintptr_t vaddr,
                                  size_t len)
{
    unmap_range_impl(dir_phys, vaddr, len, true);
}

void paging_user_protect(phys_addr_t dir_phys, uintptr_t vaddr, size_t len,
                         uint32_t prot)
{
    if (len == 0 || !paging_user_range_in_bounds(vaddr, len))
        return;

    const phys_addr_t pa = dir_phys ? dir_phys : paging_current_dir_phys();
    if (!pa || pa == kernel_pml4_phys)
        return;

    uint64_t *pml4 = (uint64_t *)phys_to_virt(pa);
    const uint64_t start = (uint64_t)vaddr & ~(PAGE_SIZE - 1);
    const uint64_t end = ((uint64_t)vaddr + (uint64_t)len + PAGE_SIZE - 1) &
                         ~(PAGE_SIZE - 1);
    bool changed = false;

    for (uint64_t va = start; va < end; va += PAGE_SIZE)
    {
        uint64_t *pte = walk_pte(pml4, va);
        if (!pte || !(*pte & PTE_OCCUPIED))
            continue;

        const phys_addr_t frame = *pte & PTE_ADDR_MASK;
        const uint64_t cache_bits = *pte & (PTE_PCD | PTE_PWT);
        uint64_t flags = cache_bits;

        if (prot != 0)
        {
            flags |= PTE_PRESENT | PTE_USER;
            if (prot & 2u) /* PROT_WRITE */
                flags |= PTE_RW;
            if (!(prot & 4u)) /* !PROT_EXEC */
                flags |= nx_mask();
        }
        else
        {
            flags |= PTE_PROT_NONE;
        }

        *pte = frame | flags;
        changed = true;
    }

    if (changed)
        paging_tlb_shootdown();
}
