#include <kernel/console.h>
#include <kernel/panic.h>
#include <kernel/pmm.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <arch/memlayout.h>
#include <arch/paging.h>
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
 * the real directory: usable RAM inside the 1 GiB window plus the first
 * MiB (VGA/ROM uncached).
 */

/*
 * Limit of the bootstrap map installed by boot.asm (BOOTSTRAP_MAP_MB).
 * Page tables allocated before the CR3 switch must be reachable through
 * the bootstrap direct map.
 */
#define BOOTSTRAP_MAP_LIMIT 0x04000000u

uint32_t *kernel_page_dir = NULL;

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
            if (pt_phys >= BOOTSTRAP_MAP_LIMIT)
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

void paging_init(const boot_memmap_t *memmap)
{
    const phys_addr_t dir_phys = pmm_alloc();
    /* Everything touched before the CR3 switch must be in the bootstrap map. */
    if (dir_phys == 0 || dir_phys >= BOOTSTRAP_MAP_LIMIT)
        panic("paging: page directory outside the bootstrap map");

    uint32_t *dir = (uint32_t *)phys_to_virt(dir_phys);
    memset(dir, 0, PMM_FRAME_SIZE);

    /* Direct-map every usable region that fits in the 1 GiB window. */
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

    kernel_page_dir = dir;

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

    if (!vga_mapping_ok())
        panic("paging: VGA uncached mapping is not writable");

    console_puts("[OK] paging init (direct map @ 0xC0000000, VGA UC)\n");
}

void map_page(uint32_t vaddr, uint32_t paddr, uint32_t flags)
{
    const uint32_t pd_idx = vaddr >> 22;
    const uint32_t pt_idx = (vaddr >> 12) & 0x3FF;

    uint32_t *page_dir = kernel_page_dir;
    if (page_dir == NULL)
        panic("map_page: paging not initialized");

    if (!(page_dir[pd_idx] & PAGING_PAGE_PRESENT))
    {
        const phys_addr_t new_pt = pmm_alloc();
        uint32_t *pt = (uint32_t *)phys_to_virt(new_pt);
        memset(pt, 0, PMM_FRAME_SIZE);
        page_dir[pd_idx] = (uint32_t)new_pt | PAGING_PAGE_PRESENT |
                           PAGING_PAGE_RW | PAGING_PAGE_USER;
    }

    uint32_t *pt = (uint32_t *)phys_to_virt(page_dir[pd_idx] & ~0xFFFu);

    /* A user page requires the directory entry to allow user access too. */
    page_dir[pd_idx] |= (flags & (PAGING_PAGE_USER | PAGING_PAGE_RW));

    pt[pt_idx] = paddr | flags;

    asm volatile("invlpg (%0)" ::"r"(vaddr) : "memory");
}
