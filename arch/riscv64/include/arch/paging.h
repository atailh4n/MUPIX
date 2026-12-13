#ifndef __ARCH_RISCV64_PAGING_H
#define __ARCH_RISCV64_PAGING_H

#include <stdint.h>

/*
 * Sv39 virtual layout (39-bit virtual addresses, 4 KiB granules).
 *
 *   0xFFFFFFC000000000  direct map: VA = DIRECT_MAP_BASE + physical
 *   0xFFFFFFFF80000000  kernel image (text/rodata/data/bss)
 *
 * Both regions are in the upper canonical half.  The direct map uses
 * one 1 GiB leaf for RAM at 0xFFFFFFC080000000 (physical 0x80000000),
 * so the device MMIO below 1 GiB is not part of it; devices are mapped
 * page by page at DIRECT_MAP_BASE + physical as well.
 *
 * Kernel code executes from the higher-half kernel mapping, not from
 * the direct map: the direct map is R+W with X cleared.
 */
#define KERNEL_VIRT_BASE 0xFFFFFFFF80000000ULL
#define DIRECT_MAP_BASE  0xFFFFFFC000000000ULL

/* Physical address of an object in the direct map.  uintptr_t in the
 * shared libc headers is 32-bit (it also serves the i386 build), so the
 * address arithmetic is done in uint64_t. */
#define DIRECT_MAP(pa) ((void *)(uint64_t)(DIRECT_MAP_BASE + (uint64_t)(pa)))

/* Physical load address of the kernel image, handed over by the boot
 * stub and stored by main().  Needed because a PC-relative reference
 * from higher-half code to the low physical link symbols does not fit
 * in a 32-bit relocation. */
extern uint64_t kernel_phys_base;

/*
 * Build the final Sv39 tables (kernel image with per-section
 * permissions, direct map for RAM, device MMIO), switch satp and drop
 * the bootstrap identity map.  dtb_va is the direct-map address of the
 * device tree, used to read /memory and the device ranges.
 *
 * Must be called from the higher half with the bootstrap tables active.
 */
void paging_init(uint64_t dtb_va);

/*
 * Called once the kernel runs from the higher half: clears execute
 * permission from the direct-map leaf, which was executable only for
 * the bootstrap hand-off.
 */
void paging_lock_down(void);

/*
 * paging_map_mmio - Map a physical device window into the direct map
 *
 * Maps [phys, phys+len) at DIRECT_MAP_BASE+phys as kernel-only R+W (no U,
 * no X), rounding out to whole 4 KiB pages.  It reuses the same
 * bump-allocated page-table arena as paging_init().
 *
 * Device memory is mapped as normal cacheable memory here: rv64gc has no
 * Svpbmt, so the page tables cannot express "I/O, non-cacheable"; QEMU does
 * not model cacheability and real platforms rely on PMAs.  Volatile
 * accesses plus the virtio fences (see arch/virtio.h) provide ordering.
 *
 * Call this only before pmm_init(): build_memmap() reserves everything up
 * to paging_arena_used_end(), so extending the arena afterwards would
 * overlap frames the PMM believes it owns.
 */
void paging_map_mmio(uint64_t phys, uint64_t len);

/* Physical address of the active root table. */
uint64_t paging_root_pa(void);

/* Number of 4 KiB pages the allocator handed out for page tables. */
uint64_t paging_table_pages(void);

/*
 * End of the page-table arena (the first byte after the last table page).
 * Everything in [kernel image end, paging_arena_used_end()) was carved out
 * of RAM before the PMM existed and must be reserved so the PMM never
 * hands out a live page table.
 */
uint64_t paging_arena_used_end(void);

/*
 * Address-space switch.  riscv64 has a single kernel address space (no
 * user mode yet), so this is a no-op until R6 introduces per-task
 * directories; the scheduler still calls it so the interface is the same
 * as i386.
 */
static inline void paging_switch(uintptr_t dir_phys)
{
    (void)dir_phys;
}

/*
 * No user address spaces exist on riscv64 yet (R6), so there is nothing
 * to destroy.  The declaration is needed by the generic scheduler's reap
 * path, which is unreachable without user tasks.
 */
static inline void paging_destroy_dir(uintptr_t dir_phys)
{
    (void)dir_phys;
}

#endif /* __ARCH_RISCV64_PAGING_H */
