// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/console.h>
#include <kernel/device.h>
#include <kernel/panic.h>
#include <kernel/pmm.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <arch/apic.h>
#include <arch/lapic.h>
#include <arch/memlayout.h>
#include <arch/multiboot.h>
#include <arch/paging.h>
#include <arch/percpu.h>
#include <arch/spinlock.h>
#include <arch/vga.h>

/**
 * i386 paging
 *
 * The kernel runs in the higher half at 0xC0100000.  All physical memory
 * is direct-mapped at 0xC0000000, so every page-table entry is built
 * from a physical address and every table is accessed through
 * phys_to_virt().
 *
 * boot.asm installs a bootstrap directory that identity-maps the first
 * 64 MiB and direct-maps the same range.  paging_init() replaces it with
 * the real directory: usable RAM inside the direct-map window plus the
 * first MiB (VGA/ROM uncached).
 */

/*
 * Limit of the bootstrap map installed by boot.asm (BOOTSTRAP_MAP_MB).
 * Page tables allocated before the CR3 switch must be reachable through
 * the bootstrap direct map.
 */
#define BOOTSTRAP_MAP_LIMIT 0x04000000u

/* Physical address of the directory paging_init() built (shared). */
static phys_addr_t kernel_dir_phys = 0;

/*
 * Lockless per-CPU generation-ACK SMP TLB shootdown (mirrors amd64).
 * Uses 32-bit generations with signed wrap comparison to avoid 64-bit
 * atomic builtins on i386.
 */
static uint32_t tlb_generation;
static uint32_t tlb_seen[MAX_CPUS];

static inline void tlb_flush_local_all(void)
{
    uint32_t cr3;
    asm volatile("mov %%cr3, %0\n"
                 "mov %0, %%cr3\n"
                 : "=&r"(cr3)
                 :
                 : "memory");
}

void paging_tlb_shootdown_ipi(void)
{
    const uint32_t generation = __atomic_load_n(&tlb_generation, __ATOMIC_ACQUIRE);
    tlb_flush_local_all();
    __atomic_store_n(&tlb_seen[this_cpu()->index], generation, __ATOMIC_RELEASE);
}

void paging_tlb_shootdown_all(void)
{
    if (!apic_enabled() || cpu_count() <= 1)
    {
        tlb_flush_local_all();
        return;
    }

    const uint32_t irq = irq_disable_save();
    const uint32_t self = this_cpu()->index;
    const uint32_t target = __atomic_add_fetch(&tlb_generation, 1, __ATOMIC_ACQ_REL);
    paging_tlb_shootdown_ipi();
    if (lapic_send_ipi_all_others(LAPIC_TLB_SHOOTDOWN_VECTOR) != 0)
        panic("TLB: failed to send shootdown IPI");

    for (uint32_t i = 0; i < cpu_count(); i++)
    {
        if (i == self || !__atomic_load_n(&cpus[i].online, __ATOMIC_ACQUIRE))
            continue;

        for (uint32_t spin = 0;
             (int32_t)(__atomic_load_n(&tlb_seen[i], __ATOMIC_ACQUIRE) - target) < 0;
             spin++)
        {
            if (__atomic_load_n(&tlb_generation, __ATOMIC_ACQUIRE) !=
                __atomic_load_n(&tlb_seen[self], __ATOMIC_RELAXED))
                paging_tlb_shootdown_ipi();
            if (spin == 50000000u)
                panic("TLB: missing shootdown acknowledgement");
            cpu_relax();
        }
    }

    irq_restore(irq);
}

#define PTE_OCCUPIED (PAGING_PAGE_PRESENT | PAGING_PAGE_PROT_NONE)

static bool pt_is_empty(const uint32_t *pt)
{
    for (uint32_t i = 0; i < 1024; i++)
    {
        if (pt[i] & PTE_OCCUPIED)
            return false;
    }
    return true;
}

uint32_t *paging_current_dir(void)
{
    return this_cpu()->page_dir;
}

phys_addr_t paging_current_dir_phys(void)
{
    return this_cpu()->page_dir_phys;
}

/**
 * map_direct_range - Map [phys_start, phys_end) at KERNEL_VIRT_BASE + phys
 */
static void map_direct_range(uint32_t *dir, uint32_t phys_start, uint32_t phys_end,
                             uint32_t flags)
{
    phys_start &= ~0xFFFu;

    for (uint32_t phys = phys_start; phys < phys_end; phys += PMM_FRAME_SIZE)
    {
        const uint32_t vaddr = KERNEL_VIRT_BASE + phys;
        const uint32_t pd_idx = vaddr >> 22;
        const uint32_t pt_idx = (vaddr >> 12) & 0x3FF;

        if (!(dir[pd_idx] & PAGING_PAGE_PRESENT))
        {
            const phys_addr_t pt_phys = pmm_alloc();
            if (pt_phys == 0 || pt_phys >= BOOTSTRAP_MAP_LIMIT)
                panic("paging: page table outside the bootstrap map");

            uint32_t *pt = (uint32_t *)phys_to_virt(pt_phys);
            memset(pt, 0, PMM_FRAME_SIZE);
            dir[pd_idx] = (uint32_t)pt_phys | PAGING_PAGE_PRESENT | PAGING_PAGE_RW;
        }

        uint32_t *pt = (uint32_t *)phys_to_virt(dir[pd_idx] & ~0xFFFu);
        pt[pt_idx] = phys | flags;
    }
}

/* True if vaddr has a present mapping in the given directory. */
static bool is_mapped(const uint32_t *dir, uint32_t vaddr)
{
    const uint32_t pd_idx = vaddr >> 22;
    if (!(dir[pd_idx] & PAGING_PAGE_PRESENT))
        return false;

    const uint32_t *pt = (const uint32_t *)phys_to_virt(dir[pd_idx] & ~0xFFFu);
    return (pt[(vaddr >> 12) & 0x3FF] & PAGING_PAGE_PRESENT) != 0;
}

/**
 * paging_user_range_ok - Single authoritative user-pointer check
 *
 * Walks the active directory page by page.  The end of the range is
 * validated with the subtraction form (len > KERNEL_VIRT_BASE - addr)
 * so it can neither overflow nor reach into the kernel half.
 */
bool paging_user_range_ok(uint32_t addr, size_t len, bool write)
{
    if (len == 0)
        return true;

    if (addr >= KERNEL_VIRT_BASE || len > (size_t)(KERNEL_VIRT_BASE - addr))
        return false;

    const uint32_t *dir = paging_current_dir();
    if (dir == NULL)
        return false;

    /* Last byte of the range; the range stays below KERNEL_VIRT_BASE. */
    const uint32_t last = addr + (uint32_t)len - 1;

    for (uint32_t page = addr & ~0xFFFu;; page += 0x1000)
    {
        const uint32_t pde = dir[page >> 22];
        if (!(pde & PAGING_PAGE_PRESENT) || !(pde & PAGING_PAGE_USER))
            return false;
        if (write && !(pde & PAGING_PAGE_RW))
            return false;

        const uint32_t *pt = (const uint32_t *)phys_to_virt(pde & ~0xFFFu);
        const uint32_t pte = pt[(page >> 12) & 0x3FF];
        if (!(pte & PAGING_PAGE_PRESENT) || !(pte & PAGING_PAGE_USER))
            return false;
        if (write && !(pte & PAGING_PAGE_RW))
            return false;

        if (page >= (last & ~0xFFFu))
            break;
    }

    return true;
}

bool paging_user_page_phys(uintptr_t vaddr, phys_addr_t *paddr)
{
    if (!paddr || vaddr >= KERNEL_VIRT_BASE)
        return false;

    const uint32_t *dir = paging_current_dir();
    if (dir == NULL)
        return false;

    const uint32_t pde = dir[(uint32_t)vaddr >> 22];
    if (!(pde & PAGING_PAGE_PRESENT) || !(pde & PAGING_PAGE_USER))
        return false;

    const uint32_t *pt = (const uint32_t *)phys_to_virt(pde & ~0xFFFu);
    const uint32_t pte = pt[((uint32_t)vaddr >> 12) & 0x3FF];
    if (!(pte & PAGING_PAGE_PRESENT) || !(pte & PAGING_PAGE_USER))
        return false;

    *paddr = (phys_addr_t)((pte & ~0xFFFu) | ((uint32_t)vaddr & 0xFFFu));
    return true;
}

uint64_t paging_user_rss(phys_addr_t dir_phys)
{
    uint64_t pages = 0;

    if (!dir_phys)
        return 0;

    const uint32_t *dir = (const uint32_t *)phys_to_virt(dir_phys);
    for (uint32_t pd = 0; pd < 1024; pd++)
    {
        const uint32_t pde = dir[pd];

        if (!(pde & PAGING_PAGE_PRESENT) || !(pde & PAGING_PAGE_USER))
            continue;
        if (pde & 0x80u) /* 4 MiB page */
        {
            pages += 1024;
            continue;
        }
        const uint32_t *pt = (const uint32_t *)phys_to_virt(pde & ~0xFFFu);
        for (uint32_t i = 0; i < 1024; i++)
            if ((pt[i] & PAGING_PAGE_PRESENT) && (pt[i] & PAGING_PAGE_USER))
                pages++;
    }
    return pages * 0x1000u;
}

bool paging_user_range_free(uint32_t addr, size_t len)
{
    if (len == 0)
        return true;

    if (addr >= KERNEL_VIRT_BASE || len > (size_t)(KERNEL_VIRT_BASE - addr))
        return false;

    const uint32_t *dir = paging_current_dir();
    if (dir == NULL)
        return false;

    const uint32_t last = addr + (uint32_t)len - 1;

    for (uint32_t page = addr & ~0xFFFu;; page += 0x1000)
    {
        const uint32_t pde = dir[page >> 22];

        if (pde & PAGING_PAGE_PRESENT)
        {
            const uint32_t *pt =
                (const uint32_t *)phys_to_virt(pde & ~0xFFFu);

            if (pt[(page >> 12) & 0x3FF] & PTE_OCCUPIED)
                return false;
        }

        if (page >= (last & ~0xFFFu))
            break;
    }

    return true;
}

bool paging_user_range_in_bounds(uint32_t addr, size_t len)
{
    if (len == 0)
        return true;

    return addr < KERNEL_VIRT_BASE && len <= (size_t)(KERNEL_VIRT_BASE - addr);
}

void paging_user_unmap_range(phys_addr_t dir_phys, uint32_t vaddr, size_t len)
{
    if (len == 0)
        return;

    uint32_t *dir = (dir_phys == 0) ? paging_current_dir()
                                   : (uint32_t *)phys_to_virt(dir_phys);
    if (dir == NULL)
        return;

    const uint32_t end = vaddr + (uint32_t)len;
    bool unmapped_any = false;
    phys_addr_t empty_pts[16];
    uint32_t empty_pt_count = 0;

    for (uint32_t page = vaddr & ~0xFFFu; page < end; page += 0x1000)
    {
        const uint32_t pd_idx = page >> 22;
        if (pd_idx >= 768)
            break;
        const uint32_t pde = dir[pd_idx];

        if (!(pde & PAGING_PAGE_PRESENT))
            continue;

        uint32_t *pt = (uint32_t *)phys_to_virt(pde & ~0xFFFu);
        const uint32_t index = (page >> 12) & 0x3FF;

        if (!(pt[index] & PTE_OCCUPIED))
            continue;

        pt[index] = 0;
        unmapped_any = true;

        /* Reclaim page table when leaving its 4 MiB span if completely empty. */
        if ((index == 1023 || page + 0x1000 >= end) && pt_is_empty(pt) &&
            empty_pt_count < 16)
        {
            empty_pts[empty_pt_count++] = pde & ~0xFFFu;
            dir[pd_idx] = 0;
        }
    }

    if (unmapped_any)
        paging_tlb_shootdown_all();

    for (uint32_t i = 0; i < empty_pt_count; i++)
        pmm_free(empty_pts[i]);
}

/*
 * Same walk as paging_user_unmap_range(), returning each present leaf frame
 * to the PMM ONLY AFTER the PTE is cleared and every CPU's TLB is flushed.
 */
void paging_user_unmap_range_free(phys_addr_t dir_phys, uint32_t vaddr,
                                  size_t len)
{
    if (len == 0)
        return;

    uint32_t *dir = (dir_phys == 0) ? paging_current_dir()
                                   : (uint32_t *)phys_to_virt(dir_phys);
    if (dir == NULL)
        return;

    const uint32_t end = vaddr + (uint32_t)len;
    phys_addr_t frames[64];
    uint32_t count = 0;

    for (uint32_t page = vaddr & ~0xFFFu; page < end; page += 0x1000)
    {
        const uint32_t pd_idx = page >> 22;
        if (pd_idx >= 768)
            break;
        const uint32_t pde = dir[pd_idx];

        if (!(pde & PAGING_PAGE_PRESENT))
            continue;

        uint32_t *pt = (uint32_t *)phys_to_virt(pde & ~0xFFFu);
        const uint32_t index = (page >> 12) & 0x3FF;

        if (!(pt[index] & PTE_OCCUPIED))
            continue;

        const phys_addr_t pa = pt[index] & ~0xFFFu;
        /* Step 1: clear PTE first. */
        pt[index] = 0;
        frames[count++] = pa;

        if ((index == 1023 || page + 0x1000 >= end) && pt_is_empty(pt))
        {
            if (count == 64)
            {
                /* Step 2: flush all CPUs before freeing batch. */
                paging_tlb_shootdown_all();
                for (uint32_t k = 0; k < count; k++)
                    pmm_free(frames[k]);
                count = 0;
            }
            dir[pd_idx] = 0;
            frames[count++] = pde & ~0xFFFu;
        }

        if (count == 64)
        {
            paging_tlb_shootdown_all();
            for (uint32_t k = 0; k < count; k++)
                pmm_free(frames[k]);
            count = 0;
        }
    }

    if (count > 0)
    {
        /* Step 2: flush local + remote TLBs BEFORE Step 3: pmm_free(). */
        paging_tlb_shootdown_all();
        for (uint32_t k = 0; k < count; k++)
            pmm_free(frames[k]);
    }
}

/*
 * Rewrite leaf permissions while preserving cache attributes (PCD|PWT).
 * Flushes all CPUs' TLBs so permission downgrades take effect SMP-wide.
 */
void paging_user_protect(phys_addr_t dir_phys, uint32_t vaddr, size_t len,
                         uint32_t prot)
{
    if (len == 0)
        return;

    uint32_t *dir = (dir_phys == 0) ? paging_current_dir()
                                   : (uint32_t *)phys_to_virt(dir_phys);
    if (dir == NULL)
        return;

    const uint32_t end = vaddr + (uint32_t)len;
    bool changed = false;

    for (uint32_t page = vaddr & ~0xFFFu; page < end; page += 0x1000)
    {
        const uint32_t pd_idx = page >> 22;
        if (pd_idx >= 768)
            break;
        const uint32_t pde = dir[pd_idx];

        if (!(pde & PAGING_PAGE_PRESENT))
            continue;

        uint32_t *pt = (uint32_t *)phys_to_virt(pde & ~0xFFFu);
        const uint32_t index = (page >> 12) & 0x3FF;

        if (!(pt[index] & PTE_OCCUPIED))
            continue;

        const uint32_t cache_bits = pt[index] & (PAGING_PAGE_PCD | PAGING_PAGE_PWT);
        uint32_t flags = cache_bits;
        if (prot != 0)
        {
            flags |= PAGING_PAGE_PRESENT | PAGING_PAGE_USER;
            if (prot & 0x2)
                flags |= PAGING_PAGE_RW;
        }
        else
            flags |= PAGING_PAGE_PROT_NONE;

        pt[index] = (pt[index] & ~0xFFFu) | flags;
        changed = true;
    }

    if (changed)
        paging_tlb_shootdown_all();
}

/*
 * W^X helper for the ELF loader: clear the write bit of the leaf PTEs in
 * [vaddr, vaddr+len).  The PDE keeps PAGING_PAGE_RW (write permission is
 * the AND of PDE and PTE), so clearing the PTE is enough to make the page
 * read-only for ring 3 and ring 0 alike.  Without PAE there is no NX
 * bit, so the page stays executable: this gives read-only text, not
 * non-executable data.
 */
void paging_user_clear_write(uint32_t vaddr, size_t len)
{
    if (len == 0)
        return;

    uint32_t *dir = paging_current_dir();
    if (dir == NULL)
        return;

    const uint32_t end = vaddr + (uint32_t)len;

    for (uint32_t page = vaddr & ~0xFFFu; page < end; page += 0x1000)
    {
        const uint32_t pde = dir[page >> 22];

        if (!(pde & PAGING_PAGE_PRESENT))
            continue;

        uint32_t *pt = (uint32_t *)phys_to_virt(pde & ~0xFFFu);
        const uint32_t index = (page >> 12) & 0x3FF;

        if (!(pt[index] & PAGING_PAGE_PRESENT))
            continue;

        pt[index] &= ~PAGING_PAGE_RW;
        asm volatile("invlpg (%0)" ::"r"(page) : "memory");
    }
}

void paging_init(const boot_memmap_t *memmap, const multiboot_info_t *mb_info)
{
    const phys_addr_t dir_phys = pmm_alloc();
    /* Everything touched before the CR3 switch must be in the bootstrap map. */
    if (dir_phys == 0 || dir_phys >= BOOTSTRAP_MAP_LIMIT)
        panic("paging: page directory outside the bootstrap map");

    uint32_t *dir = (uint32_t *)phys_to_virt(dir_phys);
    memset(dir, 0, PMM_FRAME_SIZE);

    /* Direct-map every usable region that fits in the direct-map window. */
    for (size_t i = 0; i < memmap->region_count; i++)
    {
        const boot_mem_region_t *region = &memmap->regions[i];
        if (!region->usable || region->start >= DIRECT_MAP_LIMIT)
            continue;

        uint32_t end = (region->end > DIRECT_MAP_LIMIT)
                           ? DIRECT_MAP_LIMIT
                           : (uint32_t)region->end;
        if (end > region->start)
            map_direct_range(dir, (uint32_t)region->start, end,
                             PAGING_PAGE_PRESENT | PAGING_PAGE_RW);
    }

    /*
     * Always map the first MiB: GRUB/Multiboot data and legacy devices
     * live there.  The VGA/ROM window is uncached; below it is normal
     * write-back RAM.
     */
    map_direct_range(dir, 0x000000, 0x0A0000, PAGING_PAGE_PRESENT | PAGING_PAGE_RW);
    map_direct_range(dir, 0x0A0000, 0x100000,
                     PAGING_PAGE_PRESENT | PAGING_PAGE_RW | PAGING_PAGE_PCD);

    /* Verify the new directory before it becomes live. */
    if (!is_mapped(dir, KERNEL_VIRT_BASE + 0x1000))
        panic("paging: phys 0x1000 missing from direct map");

    const uint32_t vga_virt = (uint32_t)phys_to_virt(VGA_PHYS);
    if (!is_mapped(dir, vga_virt))
        panic("paging: VGA missing from direct map");

    const uint32_t *vga_pt =
        (const uint32_t *)phys_to_virt(dir[vga_virt >> 22] & ~0xFFFu);
    if (!(vga_pt[(vga_virt >> 12) & 0x3FF] & PAGING_PAGE_PCD))
        panic("paging: VGA is not uncached");

    kernel_dir_phys = dir_phys;

    /* This CPU (the BSP) is the first to load it. */
    struct cpu *cpu = this_cpu();
    cpu->page_dir = dir;
    cpu->page_dir_phys = dir_phys;

    /*
     * Keep interrupts out across the switch: handlers must never run
     * against a half-installed address space.
     */
    asm volatile("cli");
    asm volatile("mov %0, %%cr3" : : "r"((uint32_t)dir_phys) : "memory");
    asm volatile("sti");

    /*
     * The bootstrap identity map is gone: this directory has no entries
     * below KERNEL_VIRT_BASE (low addresses only appear later as user
     * mappings).  Everything the kernel needs is in the direct map.
     */
    (void)*(volatile uint32_t *)phys_to_virt(0x1000);

    console_puts("[OK] direct map: 0x1000 -> 0x");
    console_put_hex((uint32_t)phys_to_virt(0x1000));
    console_puts("\n");

    /* A frame handed out by the PMM must be writable through the direct map. */
    const phys_addr_t probe = pmm_alloc();
    if (probe == 0)
        panic("paging: out of memory for direct-map probe");
    volatile uint32_t *probe_virt = (volatile uint32_t *)phys_to_virt(probe);
    *probe_virt = 0x5A5A1234;
    if (*probe_virt != 0x5A5A1234)
        panic("paging: allocated frame not reachable via direct map");
    pmm_free(probe);

    console_puts("[OK] direct map: frame 0x");
    console_put_hex((uint32_t)probe);
    console_puts(" write/read verified\n");

    /* The top of managed RAM must be covered as well (walk only, no write). */
    const uint32_t top = (uint32_t)pmm_max_phys() - 1;
    if (!is_mapped(dir, (uint32_t)phys_to_virt(top)))
        panic("paging: top of RAM missing from direct map");

    /*
     * The VGA text buffer at 0xB8000 is only probed when it is the screen.
     * When the bootloader set a linear graphics mode (Multiboot video
     * fields present), the VBE mode has already reprogrammed the VGA
     * hardware and 0xB8000 no longer behaves as writable text memory, so
     * the probe would fail for a legitimate boot.  The framebuffer itself
     * is mapped later (arch_fb_init, after mmio_init) and is not part of
     * this directory.
     *
     * A failed probe is not fatal: with `-vga none` the text buffer is
     * simply not backed by a display, and the serial log is the console.
     */
    if (!multiboot_has_framebuffer(mb_info))
    {
        if (!vga_mapping_ok())
            console_puts("[--] vga: text buffer not writable, serial only\n");
    }

    console_puts("[OK] paging init (direct map @ 0xC0000000)\n");
}

int map_page(uint32_t vaddr, uint32_t paddr, uint32_t flags)
{
    const uint32_t pd_idx = vaddr >> 22;
    const uint32_t pt_idx = (vaddr >> 12) & 0x3FF;

    uint32_t *page_dir = paging_current_dir();
    if (page_dir == NULL)
        return -1;

    /*
     * User pages live in the private lower half only.  A user mapping at
     * or above KERNEL_VIRT_BASE would alias the direct map or the kernel
     * image into ring 3.
     */
    if ((flags & (PAGING_PAGE_USER | PAGING_PAGE_PROT_NONE)) && vaddr >= KERNEL_VIRT_BASE)
        return -1;

    if (!(page_dir[pd_idx] & PAGING_PAGE_PRESENT))
    {
        const phys_addr_t new_pt = pmm_alloc();
        if (new_pt == 0)
            return -1;
        uint32_t *pt = (uint32_t *)phys_to_virt(new_pt);
        memset(pt, 0, PMM_FRAME_SIZE);
        page_dir[pd_idx] = (uint32_t)new_pt | PAGING_PAGE_PRESENT |
                           PAGING_PAGE_RW | PAGING_PAGE_USER;
    }

    uint32_t *pt = (uint32_t *)phys_to_virt(page_dir[pd_idx] & ~0xFFFu);

    if (pt[pt_idx] & PAGING_PAGE_PROT_NONE)
        return -1;

    /* A user page requires the directory entry to allow user access too. */
    page_dir[pd_idx] |= (flags & (PAGING_PAGE_USER | PAGING_PAGE_RW));

    pt[pt_idx] = paddr | flags;

    asm volatile("invlpg (%0)" ::"r"(vaddr) : "memory");
    return 0;
}

phys_addr_t paging_kernel_dir_phys(void)
{
    return kernel_dir_phys;
}

phys_addr_t paging_create_user_dir(void)
{
    if (kernel_dir_phys == 0)
        return 0;

    const phys_addr_t dir_phys = pmm_alloc();
    if (dir_phys == 0)
        return 0;

    uint32_t *dir = (uint32_t *)phys_to_virt(dir_phys);
    const uint32_t *kdir = (const uint32_t *)phys_to_virt(kernel_dir_phys);

    /*
     * Private user half, shared kernel half.  The kernel page tables
     * (direct map, kernel image, VGA) are referenced, never copied.
     */
    memset(dir, 0, PMM_FRAME_SIZE);
    for (uint32_t i = 768; i < 1024; i++)
        dir[i] = kdir[i];

    return dir_phys;
}

void paging_destroy_dir(phys_addr_t dir_phys)
{
    if (dir_phys == 0)
        return;

    if (dir_phys == kernel_dir_phys)
        panic("paging_destroy_dir: refusing to destroy the kernel directory");

    uint32_t *dir = (uint32_t *)phys_to_virt(dir_phys);
    if (dir == paging_current_dir())
        panic("paging_destroy_dir: refusing to destroy the active directory");

    for (uint32_t i = 0; i < 768; i++)
    {
        if (!(dir[i] & PAGING_PAGE_PRESENT))
            continue;

        uint32_t *pt = (uint32_t *)phys_to_virt(dir[i] & ~0xFFFu);
        for (uint32_t j = 0; j < 1024; j++)
        {
            if (pt[j] & PTE_OCCUPIED)
                pmm_free(pt[j] & ~0xFFFu);
        }

        pmm_free(dir[i] & ~0xFFFu);
        dir[i] = 0;
    }

    pmm_free(dir_phys);
}

phys_addr_t paging_clone_dir(phys_addr_t src_phys, const vma_t *src_vmas)
{
    if (src_phys == 0)
        src_phys = kernel_dir_phys;
    if (src_phys == 0)
        return 0;

    const phys_addr_t dst_phys = paging_create_user_dir();
    if (dst_phys == 0)
        return 0;

    const uint32_t *src = (const uint32_t *)phys_to_virt(src_phys);
    uint32_t *dst = (uint32_t *)phys_to_virt(dst_phys);

    for (uint32_t i = 0; i < 768; i++)
    {
        if (!(src[i] & PAGING_PAGE_PRESENT))
            continue;

        const uint32_t *src_pt = (const uint32_t *)phys_to_virt(src[i] & ~0xFFFu);

        for (uint32_t j = 0; j < 1024; j++)
        {
            if (!(src_pt[j] & PTE_OCCUPIED))
                continue;

            const uint32_t vaddr = (i << 22) | (j << 12);
            const uint32_t src_pa = src_pt[j] & ~0xFFFu;

            /*
             * Skip non-inherited mappings: device MMIO windows, SHM/display
             * framebuffer mappings (which live outside DIRECT_MAP_LIMIT and
             * have no cloned VMA), or any physical frame outside direct map.
             */
            if (vma_addr_skip_fork(src_vmas, vaddr))
                continue;
            if (vaddr >= (uint32_t)DEVICE_MMIO_AREA_BASE &&
                vaddr - (uint32_t)DEVICE_MMIO_AREA_BASE < DEVICE_MMIO_AREA_SIZE)
                continue;
            if (src_pa >= DIRECT_MAP_LIMIT)
                continue;

            const phys_addr_t frame = pmm_alloc();
            if (frame == 0)
            {
                paging_destroy_dir(dst_phys);
                return 0;
            }

            memcpy(phys_to_virt(frame), phys_to_virt(src_pa), PMM_FRAME_SIZE);

            if (!(dst[i] & PAGING_PAGE_PRESENT))
            {
                const phys_addr_t pt_phys = pmm_alloc();
                if (pt_phys == 0)
                {
                    pmm_free(frame);
                    paging_destroy_dir(dst_phys);
                    return 0;
                }

                memset(phys_to_virt(pt_phys), 0, PMM_FRAME_SIZE);
                dst[i] = (uint32_t)pt_phys | (src[i] & 0xFFF);
            }

            uint32_t *dst_pt = (uint32_t *)phys_to_virt(dst[i] & ~0xFFFu);
            dst_pt[j] = (uint32_t)frame | (src_pt[j] & 0xFFF);
        }
    }

    return dst_phys;
}

void paging_switch(phys_addr_t dir_phys)
{
    const phys_addr_t target = (dir_phys != 0) ? dir_phys : kernel_dir_phys;
    uint32_t *dir = (uint32_t *)phys_to_virt(target);
    struct cpu *cpu = this_cpu();

    if (dir == cpu->page_dir && target == cpu->page_dir_phys)
        return;

    cpu->page_dir = dir;
    cpu->page_dir_phys = target;

    /* The only CR3 write outside paging_init().  Per CPU: no TLB shootdown
     * is needed because page tables are only modified by the task that
     * owns them (see the SMP notes in paging.h). */
    asm volatile("mov %0, %%cr3" : : "r"((uint32_t)target) : "memory");
}
