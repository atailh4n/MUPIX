// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdint.h>
#include <stddef.h>
#include <arch/console.h>
#include <arch/paging.h>
#include <arch/memlayout.h>
#include <arch/percpu.h>
#include <arch/sbi.h>
#include <kernel/device.h>
#include <kernel/fdt.h>
#include <kernel/pmm.h>
#include <string.h>

/*
 * Sv39 paging for riscv64.
 *
 * The bootstrap tables built in boot/head.S map two 1 GiB leaves:
 * identity (to keep executing right after satp is written) and the
 * direct map of RAM (to enter the kernel).  This file builds the final
 * root from scratch with a bump allocator, so the identity leaf simply
 * does not exist in it: the boot page is unmapped when satp is switched.
 *
 * Page table entries (PTE):
 *   63:54 reserved, 53:10 PPN, 9:8 RSW, 7 D, 6 A, 5 G, 4 U, 3 X, 2 W,
 *   1 R, 0 V.  A leaf needs V and at least one of R/W/X; R implies
 *   readable and W implies R.  Non-leaf entries carry only V.
 *
 * A/D: Sv39 implementations either update the accessed/dirty bits in
 * hardware (Svadu) or raise a page fault when they are clear (Svade).
 * QEMU advertises Svadu, but real cores commonly fault, so every leaf
 * we create has A and D set from the start.  That is always safe:
 * hardware that manages A/D just keeps them set.
 *
 * Cacheability: rv64gc has no Svpbmt, so every mapping is "normal,
 * cacheable" memory as far as the page tables are concerned.  QEMU does
 * not model cacheability at all; a real platform would set up PMAs for
 * the device windows.  This is a known limitation of the R2 bring-up.
 */

#define PAGE_SIZE 4096ULL

/* Leaf PTE permission bits. */
#define PTE_V (1ULL << 0)
#define PTE_R (1ULL << 1)
#define PTE_W (1ULL << 2)
#define PTE_X (1ULL << 3)
#define PTE_U (1ULL << 4)
#define PTE_G (1ULL << 5)
#define PTE_A (1ULL << 6)
#define PTE_D (1ULL << 7)
/* RSW bit 8 tracks a retained frame when V is clear. Clearing U alone
 * would still allow the supervisor to read the page during usercopy. */
#define PTE_PROT_NONE (1ULL << 8)
#define PTE_OCCUPIED (PTE_V | PTE_PROT_NONE)

#define PTE_PPN_SHIFT 10
#define PTE_PA(pte)   (((pte) >> PTE_PPN_SHIFT) << 12)

/* satp: mode 8 = Sv39, ASID 0, PPN in bits 43:0. */
#define SATP_SV39 (8ULL << 60)

/* Level indices of a 39-bit virtual address. */
#define L2_INDEX(va) (((va) >> 30) & 0x1FF)
#define L1_INDEX(va) (((va) >> 21) & 0x1FF)
#define L0_INDEX(va) (((va) >> 12) & 0x1FF)

/* Device windows are mapped whole; cap them so a bogus DTB cannot
 * exhaust the early allocator. */
#define MAX_DEVICE_WINDOW (8ULL << 20)

/*
 * Symbols.  Until the final jump the kernel may run through its direct
 * map, where the absolute value of a symbol is its alias, not its linked
 * address.  Only *differences* between symbols are invariant, so all the
 * address arithmetic below uses differences and the KERNEL_VIRT_BASE
 * constant.
 */
extern char __kernel_start[], __kernel_end[];
extern char __text_end[], __rodata_end[];

/* Bump allocator over /memory above the kernel image. */
static uint64_t arena_next;
static uint64_t arena_end;
static uint64_t table_pages;
static uint64_t root_pa;
static uint64_t direct_leaf;   /* root index of the first RAM direct-map leaf */
static uint64_t direct_leaf_count;

/* Written in .data so the identity/direct-map comparison reads the
 * same value through both mappings. */
volatile uint64_t paging_probe_value = 0x4d55504958504147ULL; /* "MUPIXPAG" */

static uint64_t kernel_image_size(void)
{
    return (uint64_t)__kernel_end - (uint64_t)__kernel_start;
}

static void *memzero(void *dst, uint64_t n)
{
    uint8_t *p = (uint8_t *)dst;
    uint64_t i;

    for (i = 0; i < n; i++)
        p[i] = 0;
    return dst;
}

static void paging_panic(const char *what)
{
    console_puts("[paging] fatal: ");
    console_puts(what);
    console_putc('\n');
    sbi_shutdown();
}

/*
 * Allocate one zeroed 4 KiB page table.  Returns its physical address;
 * tables are reached through the direct map.
 */
static uint64_t table_alloc(void)
{
    uint64_t pa;
    uint64_t *table;

    if (arena_next > arena_end || PAGE_SIZE > arena_end - arena_next)
        paging_panic("out of memory for page tables");

    pa = arena_next;
    arena_next += PAGE_SIZE;

    table = (uint64_t *)DIRECT_MAP(pa);
    memzero(table, PAGE_SIZE);
    table_pages++;
    return pa;
}

static uint64_t *table_at(uint64_t pa)
{
    return (uint64_t *)DIRECT_MAP(pa);
}

static uint64_t make_pte(uint64_t pa, uint64_t flags)
{
    return ((pa >> 12) << PTE_PPN_SHIFT) | flags;
}

static void tlb_flush(void)
{
    asm volatile("sfence.vma" : : : "memory");
}

/* Map one 4 KiB page with the given permission bits. */
static void map_page(uint64_t va, uint64_t pa, uint64_t flags)
{
    uint64_t *l2 = table_at(root_pa);
    uint64_t *l1;
    uint64_t *l0;

    if (!(l2[L2_INDEX(va)] & PTE_V))
        l2[L2_INDEX(va)] = make_pte(table_alloc(), PTE_V);
    else if (l2[L2_INDEX(va)] & (PTE_R | PTE_W | PTE_X))
        paging_panic("virtual address already mapped by a larger page");
    l1 = table_at(PTE_PA(l2[L2_INDEX(va)]));

    if (l1[L1_INDEX(va)] & (PTE_R | PTE_W | PTE_X))
        paging_panic("virtual address already mapped by a megapage");
    if (!(l1[L1_INDEX(va)] & PTE_V))
        l1[L1_INDEX(va)] = make_pte(table_alloc(), PTE_V);
    l0 = table_at(PTE_PA(l1[L1_INDEX(va)]));

    if (l0[L0_INDEX(va)] & PTE_V)
        paging_panic("page mapped twice");

    l0[L0_INDEX(va)] = make_pte(pa, flags | PTE_V | PTE_A | PTE_D);
}

static void map_range(uint64_t va, uint64_t pa, uint64_t size, uint64_t flags)
{
    uint64_t off;

    for (off = 0; off < size; off += PAGE_SIZE)
        map_page(va + off, pa + off, flags);
}

/*
 * Kernel-only R+W mapping of a physical device window at its direct-map
 * alias.  Normal cacheable memory is the only thing Sv39 can express on
 * rv64gc (no Svpbmt); QEMU does not model cacheability and real hardware
 * uses PMAs for device windows, so this is correct on the target and a
 * documented limitation elsewhere.  See arch/paging.h.
 */
void paging_map_mmio(uint64_t phys, uint64_t len)
{
    uint64_t start = phys & ~(PAGE_SIZE - 1);
    uint64_t end = (phys + len + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);

    if (end <= start)
        return;
    map_range(DIRECT_MAP_BASE + start, start, end - start, PTE_R | PTE_W);
}

/*
 * Kernel image: text R+X, rodata R, data/bss R+W.  Sections are page
 * aligned by the linker script, so every page has a single owner.
 */
static void map_kernel(void)
{
    uint64_t off;
    uint64_t size = kernel_image_size();
    uint64_t text = (uint64_t)__text_end - (uint64_t)__kernel_start;
    uint64_t rodata = (uint64_t)__rodata_end - (uint64_t)__kernel_start;

    for (off = 0; off < size; off += PAGE_SIZE)
    {
        uint64_t flags;

        if (off < text)
            flags = PTE_R | PTE_X;
        else if (off < rodata)
            flags = PTE_R;
        else
            flags = PTE_R | PTE_W;

        map_page(KERNEL_VIRT_BASE + off, kernel_phys_base + off, flags);
    }
}

/*
 * Map a device window at its physical address through the direct map,
 * R+W, no execute.
 */
static void map_device(const void *reg, uint32_t addr_cells,
                       uint32_t size_cells)
{
    uint64_t base = fdt_read_cells(reg, 0, addr_cells);
    uint64_t size = fdt_read_cells(reg, addr_cells, size_cells);

    if (size == 0)
        return;
    if (size > MAX_DEVICE_WINDOW)
        size = MAX_DEVICE_WINDOW;

    map_range(DIRECT_MAP_BASE + base, base, size, PTE_R | PTE_W);
}

static void map_device_compat(const char *compat, uint32_t addr_cells,
                              uint32_t size_cells)
{
    uint32_t node, len;
    const void *reg;

    if (fdt_find_compatible(compat, &node) != 0)
        return;
    reg = fdt_get_prop(node, "reg", &len);
    if (!reg || len < (addr_cells + size_cells) * 4)
        return;
    map_device(reg, addr_cells, size_cells);
}

/*
 * Every virtio-mmio slot under /soc is mapped here, up front.  The virtio
 * driver probes them later, after the PMM owns the memory past
 * paging_arena_used_end(), and the page-table arena must not be extended
 * past pmm_init() (see paging_map_mmio()).
 */
static void map_virtio_mmio(uint32_t addr_cells, uint32_t size_cells)
{
    uint32_t soc, node, len;
    const void *reg;

    if (fdt_find_path("/soc", &soc) != 0)
        return;

    for (int rc = fdt_first_child(soc, &node); rc == 0;
         rc = fdt_next_sibling(node, &node))
    {
        if (!fdt_node_compatible(node, "virtio,mmio"))
            continue;
        reg = fdt_get_prop(node, "reg", &len);
        if (!reg)
            continue;
        for (uint32_t i = 0; i + addr_cells + size_cells <= len / 4;
             i += addr_cells + size_cells)
        {
            uint64_t base = fdt_read_cells(reg, i, addr_cells);
            uint64_t size = fdt_read_cells(reg, i + addr_cells, size_cells);

            paging_map_mmio(base, size);
        }
    }
}

static void map_devices(void)
{
    uint32_t addr_cells, size_cells;

    fdt_cells(&addr_cells, &size_cells);

    map_device_compat("ns16550a", addr_cells, size_cells);         /* UART  */
    map_device_compat("riscv,plic0", addr_cells, size_cells);      /* PLIC  */
    map_device_compat("riscv,clint0", addr_cells, size_cells);     /* CLINT */
    map_device_compat("riscv,aclint-mtimer", addr_cells, size_cells);
    map_device_compat("riscv,aclint-mswi", addr_cells, size_cells);
    map_device_compat("google,goldfish-rtc", addr_cells, size_cells); /* RTC */
    map_virtio_mmio(addr_cells, size_cells);                       /* virtio-mmio */
}

/* Physical RAM described by /memory, used for the direct map and the
 * page-table arena. */
static int read_memory(uint64_t *base, uint64_t *size)
{
    uint32_t node, len, addr_cells, size_cells;
    const void *reg;

    if (fdt_find_device_type("memory", &node) != 0)
        return -1;
    reg = fdt_get_prop(node, "reg", &len);
    fdt_cells(&addr_cells, &size_cells);
    if (!reg || len < (addr_cells + size_cells) * 4)
        return -1;

    *base = fdt_read_cells(reg, 0, addr_cells);
    *size = fdt_read_cells(reg, addr_cells, size_cells);
    return (*size == 0) ? -1 : 0;
}

/*
 * Compare a kernel global through the bootstrap identity map and the
 * direct map.  Runs before the switch, while both are active.
 */
static void check_direct_map(void)
{
    uint64_t ident_va = kernel_phys_base +
                        ((uint64_t)&paging_probe_value -
                         (uint64_t)__kernel_start);
    volatile uint64_t *via_identity = (volatile uint64_t *)ident_va;
    volatile uint64_t *via_direct =
        (volatile uint64_t *)DIRECT_MAP(ident_va);

    console_puts("[paging] identity ");
    console_puthex(ident_va);
    console_puts(" -> ");
    console_puthex(*via_identity);
    console_puts(", direct -> ");
    console_puthex(*via_direct);
    console_puts(*via_identity == *via_direct ? " [match]\n" : " [MISMATCH]\n");

    if (*via_identity != *via_direct)
        paging_panic("direct map does not alias the identity map");
}

static void switch_root(void)
{
    uint64_t satp = paging_satp();

    asm volatile("csrw satp, %0" : : "r"(satp) : "memory");
    tlb_flush();
}

/*
 * Identity-map the boot region in the final root.
 *
 * A hart started through SBI HSM enters the boot stub with paging off and
 * writes satp itself.  The fetch immediately after that write is still at
 * the stub's identity address, so that address must be translated by the
 * new root or the hart faults on its own next instruction.  Only the boot
 * region is mapped (R+X, kernel-only); it is reserved in the PMM and holds
 * no live kernel data after boot.
 */
static void map_boot_trampoline(uint64_t boot_phys_base)
{
    uint64_t pa;

    if (boot_phys_base == 0)
        return;

    for (pa = boot_phys_base & ~(PAGE_SIZE - 1); pa < kernel_phys_base;
         pa += PAGE_SIZE)
        map_page(pa, pa, PTE_R | PTE_X);

    console_puts("[paging] AP trampoline identity-mapped ");
    console_puthex(boot_phys_base);
    console_puts(" - ");
    console_puthex(kernel_phys_base);
    console_putc('\n');
}

void paging_init(uint64_t dtb_va, uint64_t boot_phys_base,
                 uint64_t initrd_start, uint64_t initrd_end)
{
    uint64_t ram_base = 0, ram_size = 0;
    uint64_t dtb_pa = dtb_va - DIRECT_MAP_BASE;
    uint64_t limit;

    if (read_memory(&ram_base, &ram_size) != 0)
        paging_panic("/memory not found in the device tree");

    /*
     * Arena: RAM above the kernel image, below the device tree (the DTB
     * is reserved memory that must not be handed out).
     */
    arena_next = (kernel_phys_base + kernel_image_size() + PAGE_SIZE - 1) &
                 ~(PAGE_SIZE - 1);
    limit = ram_base + ram_size;
    if (dtb_pa > ram_base && dtb_pa < limit)
        limit = dtb_pa;
    /* Reserve the bootloader image before the very first table allocation.
     * Only the first RAM range is mapped at this point. */
    if (initrd_end) {
        if (initrd_start < arena_next || initrd_end <= initrd_start ||
            initrd_end > ram_base + ram_size || initrd_end > DIRECT_MAP_LIMIT ||
            (initrd_start < dtb_pa + fdt_totalsize() && dtb_pa < initrd_end))
            paging_panic("invalid boot initrd range");
        if (initrd_start < limit)
            limit = initrd_start;
    }
    if (arena_next >= limit)
        paging_panic("no RAM left for page tables");
    arena_end = limit;

    root_pa = table_alloc();

    /*
     * Direct map: one 1 GiB leaf per gigabyte of RAM.  X is set for the
     * hand-off only (the kernel still executes from this alias until it
     * enters the higher half) and cleared by paging_lock_down().
     */
    if ((ram_base & ((1ULL << 30) - 1)) != 0)
        paging_panic("RAM is not 1 GiB aligned");
    direct_leaf = L2_INDEX(DIRECT_MAP_BASE + ram_base);
    direct_leaf_count = (ram_size + (1ULL << 30) - 1) >> 30;
    for (uint64_t i = 0; i < direct_leaf_count; i++)
    {
        table_at(root_pa)[direct_leaf + i] =
            make_pte(ram_base + (i << 30),
                     PTE_V | PTE_R | PTE_W | PTE_X | PTE_A | PTE_D);
    }

    map_kernel();
    map_devices();
    map_boot_trampoline(boot_phys_base);

    check_direct_map();

    console_puts("[paging] Sv39 satp ");
    console_puthex(SATP_SV39 | (root_pa >> 12));
    console_puts(", kernel VA ");
    console_puthex(KERNEL_VIRT_BASE);
    console_puts(", direct map ");
    console_puthex(DIRECT_MAP_BASE);
    console_putc('\n');
    console_puts("[paging] mapped RAM ");
    console_puthex(ram_size);
    console_puts(" (");
    console_putdec64((uint64_t)(ram_size >> 20));
    console_puts(" MiB, direct map), page-table pages ");
    console_putdec64(table_pages);
    console_putc('\n');

    /*
     * The final root has no identity mapping: from here on the boot page
     * at 0x80200000 is only reachable through the direct map.
     */
    switch_root();
}

/*
 * Called once the kernel runs from the higher half: drop execute
 * permission from the direct-map leaf (it was left executable during
 * the hand-off, see boot/head.S).
 */
void paging_lock_down(void)
{
    for (uint64_t i = 0; i < direct_leaf_count; i++)
        table_at(root_pa)[direct_leaf + i] &= ~PTE_X;
    tlb_flush();
}

uint64_t paging_root_pa(void)
{
    return root_pa;
}

uint64_t paging_satp(void)
{
    return SATP_SV39 | (root_pa >> 12);
}

phys_addr_t paging_current_dir_phys(void)
{
    return this_cpu()->page_dir_phys;
}

uint64_t paging_table_pages(void)
{
    return table_pages;
}

uint64_t paging_arena_used_end(void)
{
    return arena_next;
}

/*
 * The kernel image is linked in the higher half, but loaded at a physical
 * address the boot stub passes in.  Only differences of virtual symbols
 * are relocation-safe from higher-half code, so the physical bounds are
 * the runtime load base plus the virtual image size.
 */
uintptr_t arch_kernel_phys_start(void)
{
    return (uintptr_t)kernel_phys_base;
}

uintptr_t arch_kernel_phys_end(void)
{
    return (uintptr_t)kernel_phys_base +
           ((uintptr_t)__kernel_end - (uintptr_t)__kernel_start);
}

/* ------------------------------------------------------------------ */
/* User address spaces (R6a)                                           */
/* ------------------------------------------------------------------ */

/*
 * Root index that separates the two Sv39 halves.  Everything below is
 * user space, everything at or above is the shared kernel mapping
 * (direct map at 256, kernel image at 510).
 */
#define USER_ROOT_ENTRIES 256

/*
 * Allocate one zeroed user page table from the PMM (the boot arena is
 * gone by the time user address spaces exist) and return its physical
 * address through @out_virt.
 */
static bool pt_is_empty(const uint64_t *tbl)
{
    for (uint64_t i = 0; i < 512; i++)
    {
        if (tbl[i] & PTE_OCCUPIED)
            return false;
    }
    return true;
}

/* Flush local TLB and send SBI remote sfence.vma to all other online harts. */
static void tlb_flush_all_harts(uintptr_t start, size_t len)
{
    tlb_flush();

    const uint32_t ncpus = cpu_count();
    if (ncpus <= 1)
        return;

    const uint32_t self = this_cpu()->index;
    unsigned long mask = 0;
    for (uint32_t i = 0; i < ncpus; i++)
    {
        if (i == self || !cpus[i].online)
            continue;
        if (cpus[i].hartid < 64)
            mask |= (1UL << cpus[i].hartid);
    }

    if (mask != 0)
        (void)sbi_remote_sfence_vma(mask, 0, (unsigned long)start,
                                    (unsigned long)len);
}

static uint64_t user_table_try_alloc(uint64_t **out_virt)
{
    phys_addr_t pa = pmm_alloc();

    if (!pa)
        return 0;
    *out_virt = table_at(pa);
    memzero(*out_virt, PAGE_SIZE);
    return (uint64_t)pa;
}

phys_addr_t paging_create_user_dir(void)
{
    phys_addr_t dir_pa = pmm_alloc();
    uint64_t *dir;
    uint64_t *kroot;

    if (!dir_pa)
        return 0;

    dir = table_at(dir_pa);
    memzero(dir, PAGE_SIZE);

    /*
     * The kernel half is shared, never copied: user address spaces only
     * own root entries below USER_ROOT_ENTRIES.
     */
    kroot = table_at(root_pa);
    for (uint64_t i = USER_ROOT_ENTRIES; i < 512; i++)
        dir[i] = kroot[i];

    return dir_pa;
}

/*
 * fork's address-space copy: eager copy of every user leaf, shared
 * kernel half, same rules as the i386 paging_clone_dir().
 *
 * User mappings are always 4 KiB leaves built by map_user_page(), so
 * the walk expects L2 -> L1 -> L0 tables.  A larger user leaf would
 * mean a mapping this kernel never creates; rather than copying a
 * gigabyte it is treated as an error and the partially built directory
 * is destroyed (which frees whatever had already been cloned).
 */
phys_addr_t paging_clone_dir(phys_addr_t src_phys, const vma_t *src_vmas)
{
    uint64_t *src_root = table_at(src_phys ? (uint64_t)src_phys : root_pa);
    phys_addr_t dst_pa = paging_create_user_dir();
    uint64_t *dst_root;

    if (!dst_pa)
        return 0;
    dst_root = table_at(dst_pa);

    for (uint64_t i = 0; i < USER_ROOT_ENTRIES; i++)
    {
        uint64_t e2 = src_root[i];
        uint64_t *src_l1, *dst_l1;
        uint64_t dst_l1_pa;

        if (!(e2 & PTE_V))
            continue;
        if (e2 & (PTE_R | PTE_W | PTE_X))
            goto fail; /* 1 GiB user leaf: never created by this kernel */

        src_l1 = table_at(PTE_PA(e2));
        dst_l1_pa = user_table_try_alloc(&dst_l1);
        if (!dst_l1_pa)
            goto fail;
        dst_root[i] = make_pte(dst_l1_pa, PTE_V);

        for (uint64_t j = 0; j < 512; j++)
        {
            uint64_t e1 = src_l1[j];
            uint64_t *src_l0, *dst_l0;
            uint64_t dst_l0_pa;

            if (!(e1 & PTE_V))
                continue;
            if (e1 & (PTE_R | PTE_W | PTE_X))
                goto fail; /* 2 MiB user leaf */

            src_l0 = table_at(PTE_PA(e1));
            dst_l0_pa = user_table_try_alloc(&dst_l0);
            if (!dst_l0_pa)
                goto fail;
            dst_l1[j] = make_pte(dst_l0_pa, PTE_V);

            for (uint64_t k = 0; k < 512; k++)
            {
                uint64_t e0 = src_l0[k];
                phys_addr_t frame;

                if (!(e0 & PTE_OCCUPIED))
                    continue;

                /*
                 * Device MMIO mappings are not inherited and their
                 * leaves point at hardware, not RAM: copying one would
                 * hand the child a bogus RAM alias (and fault on a real
                 * device address).  Skip the reserved user/device area.
                 */
                const uint64_t vaddr = (i << 30) | (j << 21) | (k << 12);
                if (vma_addr_skip_fork(src_vmas, (uintptr_t)vaddr))
                    continue;
                if (vaddr >= (uint64_t)DEVICE_MMIO_AREA_BASE &&
                    vaddr - (uint64_t)DEVICE_MMIO_AREA_BASE <
                        DEVICE_MMIO_AREA_SIZE)
                    continue;

                frame = pmm_alloc();
                if (!frame)
                    goto fail;

                memcpy(table_at(frame), table_at(PTE_PA(e0)), PAGE_SIZE);
                dst_l0[k] = make_pte(frame, e0 & 0x3FF);
            }
        }
    }

    return dst_pa;

fail:
    paging_destroy_dir(dst_pa);
    return 0;
}

void paging_destroy_dir(phys_addr_t dir_phys)
{
    uint64_t *dir;

    if (!dir_phys)
        return;

    if ((uint64_t)dir_phys == root_pa)
        paging_panic("refusing to destroy the kernel root");
    if (this_cpu()->page_dir_phys == (uint64_t)dir_phys)
        paging_panic("refusing to destroy the active directory");

    dir = table_at(dir_phys);

    /* Only the private lower half belongs to this address space. */
    for (uint64_t i = 0; i < USER_ROOT_ENTRIES; i++)
    {
        uint64_t *l1;
        uint64_t e = dir[i];

        if (!(e & PTE_V))
            continue;

        /* A 1 GiB user leaf would own the frame directly. */
        if (e & (PTE_R | PTE_W | PTE_X))
        {
            pmm_free(PTE_PA(e));
            dir[i] = 0;
            continue;
        }

        l1 = table_at(PTE_PA(e));
        for (uint64_t j = 0; j < 512; j++)
        {
            uint64_t *l0;
            uint64_t e1 = l1[j];

            if (!(e1 & PTE_V))
                continue;

            /* A 2 MiB user leaf would own the frame directly. */
            if (e1 & (PTE_R | PTE_W | PTE_X))
            {
                pmm_free(PTE_PA(e1));
                l1[j] = 0;
                continue;
            }

            l0 = table_at(PTE_PA(e1));
            for (uint64_t k = 0; k < 512; k++)
            {
                if (l0[k] & PTE_OCCUPIED)
                    pmm_free(PTE_PA(l0[k]));
            }

            pmm_free(PTE_PA(e1));
            l1[j] = 0;
        }

        pmm_free(PTE_PA(e));
        dir[i] = 0;
    }

    pmm_free(dir_phys);
}

void paging_switch(phys_addr_t dir_phys)
{
    struct cpu *cpu = this_cpu();
    uint64_t target = dir_phys ? (uint64_t)dir_phys : root_pa;

    if (cpu->page_dir_phys == target && cpu->page_dir == table_at(target))
        return;

    cpu->page_dir = table_at(target);
    cpu->page_dir_phys = target;

    asm volatile("csrw satp, %0" : : "r"(SATP_SV39 | (target >> 12)) : "memory");
    tlb_flush();
}

int map_user_page(uint64_t vaddr, uint64_t paddr, uint64_t flags)
{
    struct cpu *cpu = this_cpu();
    uint64_t *l2 = cpu->page_dir;
    uint64_t *l1;
    uint64_t *l0;
    uint64_t e;

    if (!l2 || vaddr >= USER_TOP)
        return -1;

    /* W implies R on RISC-V. */
    if ((flags & PTE_W) && !(flags & PTE_R))
        flags |= PTE_R;

    e = l2[L2_INDEX(vaddr)];
    if (!(e & PTE_V))
    {
        uint64_t pa = user_table_try_alloc(&l1);
        if (!pa)
            return -1;
        l2[L2_INDEX(vaddr)] = make_pte(pa, PTE_V);
    }
    else
    {
        if (e & (PTE_R | PTE_W | PTE_X))
            return -1;
        l1 = table_at(PTE_PA(e));
    }

    e = l1[L1_INDEX(vaddr)];
    if (!(e & PTE_V))
    {
        uint64_t pa = user_table_try_alloc(&l0);
        if (!pa)
            return -1;
        l1[L1_INDEX(vaddr)] = make_pte(pa, PTE_V);
    }
    else
    {
        if (e & (PTE_R | PTE_W | PTE_X))
            return -1;
        l0 = table_at(PTE_PA(e));
    }

    if (l0[L0_INDEX(vaddr)] & PTE_OCCUPIED)
        return -1;

    /*
     * Non-leaf entries carry V only (U is reserved there); the leaf gets
     * U plus A/D, which the kernel sets in software (see the top comment).
     */
    if (flags & (PTE_R | PTE_W | PTE_X))
        flags |= PTE_V | PTE_U | PTE_A | PTE_D;
    else
        flags = PTE_PROT_NONE;
    l0[L0_INDEX(vaddr)] = make_pte(paddr, flags);
    tlb_flush();
    return 0;
}

/*
 * Validate a user-supplied range against the active Sv39 root.  Mirrors
 * the i386 check (arch/i386/kernel/paging.c): the whole range must be in
 * the lower canonical half, every page must be a present U=1 leaf, and a
 * write needs W (R is required for any access; W implies R on RISC-V).
 * Non-leaf entries must not be 2 MiB or 1 GiB user leaves: user mappings
 * are created 4 KiB at a time by map_user_page().
 */
bool paging_user_range_ok(uintptr_t addr, size_t len, bool write)
{
    if (len == 0)
        return true;

    if (addr >= USER_TOP || len > (size_t)(USER_TOP - addr))
        return false;

    uint64_t *l2 = this_cpu()->page_dir;
    if (!l2)
        return false;

    const uintptr_t last = addr + len - 1;

    for (uintptr_t page = addr & ~(uintptr_t)0xFFF;; page += 0x1000)
    {
        const uint64_t e2 = l2[L2_INDEX(page)];
        if (!(e2 & PTE_V) || (e2 & (PTE_R | PTE_W | PTE_X)))
            return false;

        const uint64_t e1 = table_at(PTE_PA(e2))[L1_INDEX(page)];
        if (!(e1 & PTE_V) || (e1 & (PTE_R | PTE_W | PTE_X)))
            return false;

        const uint64_t e0 = table_at(PTE_PA(e1))[L0_INDEX(page)];
        if (!(e0 & PTE_V) || !(e0 & PTE_U))
            return false;
        if (!(e0 & PTE_R))
            return false;
        if (write && !(e0 & PTE_W))
            return false;

        if (page >= (last & ~(uintptr_t)0xFFF))
            break;
    }

    return true;
}

bool paging_user_page_phys(uintptr_t vaddr, phys_addr_t *paddr)
{
    if (!paddr || vaddr >= USER_TOP)
        return false;

    uint64_t *l2 = this_cpu()->page_dir;
    if (!l2)
        return false;

    const uint64_t e2 = l2[L2_INDEX(vaddr)];
    if (!(e2 & PTE_V) || (e2 & (PTE_R | PTE_W | PTE_X)))
        return false;

    const uint64_t e1 = table_at(PTE_PA(e2))[L1_INDEX(vaddr)];
    if (!(e1 & PTE_V) || (e1 & (PTE_R | PTE_W | PTE_X)))
        return false;

    const uint64_t e0 = table_at(PTE_PA(e1))[L0_INDEX(vaddr)];
    if (!(e0 & PTE_V) || !(e0 & PTE_U) || !(e0 & PTE_R))
        return false;

    *paddr = (phys_addr_t)(PTE_PA(e0) | (vaddr & 0xFFFu));
    return true;
}

uint64_t paging_user_rss(phys_addr_t dir_phys)
{
    uint64_t pages = 0;

    if (!dir_phys)
        return 0;

    /*
     * On RISC-V the U bit is only meaningful on a LEAF PTE: intermediate
     * table entries are PTE_V alone.  Check U when a leaf is reached.
     */
    const uint64_t *l2 = (const uint64_t *)DIRECT_MAP(dir_phys);
    /* Root entries 256..511 are the shared kernel half. */
    for (uint32_t i2 = 0; i2 < 256; i2++)
    {
        const uint64_t e2 = l2[i2];

        if (!(e2 & PTE_V))
            continue;
        if (e2 & (PTE_R | PTE_W | PTE_X)) /* 1 GiB leaf */
        {
            if (e2 & PTE_U)
                pages += 512u * 512u;
            continue;
        }
        const uint64_t *l1 = (const uint64_t *)DIRECT_MAP(PTE_PA(e2));
        for (uint32_t i1 = 0; i1 < 512; i1++)
        {
            const uint64_t e1 = l1[i1];

            if (!(e1 & PTE_V))
                continue;
            if (e1 & (PTE_R | PTE_W | PTE_X)) /* 2 MiB leaf */
            {
                if (e1 & PTE_U)
                    pages += 512u;
                continue;
            }
            const uint64_t *l0 = (const uint64_t *)DIRECT_MAP(PTE_PA(e1));
            for (uint32_t i0 = 0; i0 < 512; i0++)
                if ((l0[i0] & PTE_V) && (l0[i0] & PTE_U))
                    pages++;
        }
    }
    return pages * 0x1000u;
}

bool paging_user_range_free(uintptr_t addr, size_t len)
{
    if (len == 0)
        return true;

    if (addr >= USER_TOP || len > (size_t)(USER_TOP - addr))
        return false;

    uint64_t *l2 = this_cpu()->page_dir;
    if (!l2)
        return false;

    const uintptr_t last = addr + len - 1;

    for (uintptr_t page = addr & ~(uintptr_t)0xFFF;; page += 0x1000)
    {
        const uint64_t e2 = l2[L2_INDEX(page)];

        if (e2 & PTE_V)
        {
            if (e2 & (PTE_R | PTE_W | PTE_X))
                return false; /* 1 GiB user leaf */

            const uint64_t e1 = table_at(PTE_PA(e2))[L1_INDEX(page)];

            if (e1 & PTE_V)
            {
                if (e1 & (PTE_R | PTE_W | PTE_X))
                    return false; /* 2 MiB user leaf */

                const uint64_t e0 =
                    table_at(PTE_PA(e1))[L0_INDEX(page)];

                if (e0 & PTE_OCCUPIED)
                    return false;
            }
        }

        if (page >= (last & ~(uintptr_t)0xFFF))
            break;
    }

    return true;
}

bool paging_user_range_in_bounds(uintptr_t addr, size_t len)
{
    if (len == 0)
        return true;

    return addr < USER_TOP && len <= (size_t)(USER_TOP - addr);
}

void paging_user_unmap_range(phys_addr_t dir_phys, uintptr_t vaddr, size_t len)
{
    if (len == 0)
        return;

    uint64_t *l2 = table_at(dir_phys ? (uint64_t)dir_phys : root_pa);
    const uintptr_t start = vaddr & ~(uintptr_t)0xFFF;
    const uintptr_t end = vaddr + len;
    bool unmapped_any = false;
    phys_addr_t empty_tables[32];
    uint32_t empty_count = 0;

    for (uintptr_t page = start; page < end; page += 0x1000)
    {
        const uint64_t i2 = L2_INDEX(page);
        if (i2 >= USER_ROOT_ENTRIES)
            break;
        const uint64_t e2 = l2[i2];

        if (!(e2 & PTE_V) || (e2 & (PTE_R | PTE_W | PTE_X)))
            continue;

        uint64_t *l1 = table_at(PTE_PA(e2));
        const uint64_t i1 = L1_INDEX(page);
        const uint64_t e1 = l1[i1];

        if (!(e1 & PTE_V) || (e1 & (PTE_R | PTE_W | PTE_X)))
            continue;

        uint64_t *l0 = table_at(PTE_PA(e1));
        const uint64_t i0 = L0_INDEX(page);

        if (l0[i0] & PTE_OCCUPIED)
        {
            l0[i0] = 0;
            unmapped_any = true;
        }

        if ((i0 == 511 || page + 0x1000 >= end) && pt_is_empty(l0) &&
            empty_count < 30)
        {
            l1[i1] = 0;
            empty_tables[empty_count++] = PTE_PA(e1);
            if (pt_is_empty(l1))
            {
                l2[i2] = 0;
                empty_tables[empty_count++] = PTE_PA(e2);
            }
        }
    }

    if (unmapped_any)
        tlb_flush_all_harts(start, (size_t)(end - start));

    for (uint32_t k = 0; k < empty_count; k++)
        pmm_free(empty_tables[k]);
}

/*
 * Unmap anonymous pages and return their frames ONLY AFTER clearing PTEs
 * and executing local + remote SMP TLB shootdown.
 */
void paging_user_unmap_range_free(phys_addr_t dir_phys, uintptr_t vaddr,
                                  size_t len)
{
    if (len == 0)
        return;

    uint64_t *l2 = table_at(dir_phys ? (uint64_t)dir_phys : root_pa);
    const uintptr_t start = vaddr & ~(uintptr_t)0xFFF;
    const uintptr_t end = vaddr + len;
    phys_addr_t frames[64];
    uint32_t count = 0;

    for (uintptr_t page = start; page < end; page += 0x1000)
    {
        const uint64_t i2 = L2_INDEX(page);
        if (i2 >= USER_ROOT_ENTRIES)
            break;
        const uint64_t e2 = l2[i2];

        if (!(e2 & PTE_V) || (e2 & (PTE_R | PTE_W | PTE_X)))
            continue;

        uint64_t *l1 = table_at(PTE_PA(e2));
        const uint64_t i1 = L1_INDEX(page);
        const uint64_t e1 = l1[i1];

        if (!(e1 & PTE_V) || (e1 & (PTE_R | PTE_W | PTE_X)))
            continue;

        uint64_t *l0 = table_at(PTE_PA(e1));
        const uint64_t i0 = L0_INDEX(page);
        const uint64_t e0 = l0[i0];

        if (!(e0 & PTE_OCCUPIED))
            continue;

        /* Step 1: clear leaf PTE first. */
        l0[i0] = 0;
        frames[count++] = PTE_PA(e0);

        if ((i0 == 511 || page + 0x1000 >= end) && pt_is_empty(l0))
        {
            if (count >= 62)
            {
                tlb_flush_all_harts(start, (size_t)(end - start));
                for (uint32_t k = 0; k < count; k++)
                    pmm_free(frames[k]);
                count = 0;
            }
            l1[i1] = 0;
            frames[count++] = PTE_PA(e1);
            if (pt_is_empty(l1))
            {
                l2[i2] = 0;
                frames[count++] = PTE_PA(e2);
            }
        }

        if (count == 64)
        {
            tlb_flush_all_harts(start, (size_t)(end - start));
            for (uint32_t k = 0; k < count; k++)
                pmm_free(frames[k]);
            count = 0;
        }
    }

    if (count > 0)
    {
        /* Step 2: flush local + remote harts BEFORE Step 3: pmm_free(). */
        tlb_flush_all_harts(start, (size_t)(end - start));
        for (uint32_t k = 0; k < count; k++)
            pmm_free(frames[k]);
    }
}

/*
 * Rewrite leaf permissions, keeping the frame address.  Flushes local and
 * remote TLBs so downgrades take effect SMP-wide.
 */
void paging_user_protect(phys_addr_t dir_phys, uintptr_t vaddr, size_t len,
                         uint32_t prot)
{
    if (len == 0)
        return;

    uint64_t *l2 = table_at(dir_phys ? (uint64_t)dir_phys : root_pa);
    const uintptr_t start = vaddr & ~(uintptr_t)0xFFF;
    const uintptr_t end = vaddr + len;
    bool changed = false;

    for (uintptr_t page = start; page < end; page += 0x1000)
    {
        const uint64_t i2 = L2_INDEX(page);
        if (i2 >= USER_ROOT_ENTRIES)
            break;
        const uint64_t e2 = l2[i2];

        if (!(e2 & PTE_V) || (e2 & (PTE_R | PTE_W | PTE_X)))
            continue;

        uint64_t *l1 = table_at(PTE_PA(e2));
        const uint64_t e1 = l1[L1_INDEX(page)];

        if (!(e1 & PTE_V) || (e1 & (PTE_R | PTE_W | PTE_X)))
            continue;

        uint64_t *l0 = table_at(PTE_PA(e1));
        const uint64_t e0 = l0[L0_INDEX(page)];

        if (!(e0 & PTE_OCCUPIED))
            continue;

        uint64_t flags = PTE_PROT_NONE;
        if (prot != 0)
        {
            flags = PTE_V | PTE_A | PTE_D | PTE_U;
            if (prot & 0x1)
                flags |= PTE_R;
            if (prot & 0x2)
                flags |= PTE_R | PTE_W;
            if (prot & 0x4)
                flags |= PTE_X;
        }

        l0[L0_INDEX(page)] = make_pte(PTE_PA(e0), flags);
        changed = true;
    }

    if (changed)
        tlb_flush_all_harts(start, (size_t)(end - start));
}
