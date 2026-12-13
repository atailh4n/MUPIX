#include <stdint.h>
#include <stddef.h>
#include <arch/console.h>
#include <arch/fdt.h>
#include <arch/paging.h>
#include <arch/sbi.h>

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
    uint64_t satp = SATP_SV39 | (root_pa >> 12);

    asm volatile("csrw satp, %0" : : "r"(satp) : "memory");
    tlb_flush();
}

void paging_init(uint64_t dtb_va)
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
    console_puts(" (direct map), page-table pages ");
    console_putdec(table_pages);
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
