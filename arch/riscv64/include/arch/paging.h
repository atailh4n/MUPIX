// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef __ARCH_RISCV64_PAGING_H
#define __ARCH_RISCV64_PAGING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <kernel/types.h>
#include <kernel/vma.h>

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
 * boot_phys_base is the physical address of the identity-linked boot
 * stub (head.S).  The boot region [boot_phys_base, kernel_phys_base) is
 * kept identity-mapped in the final root: a secondary hart started
 * through SBI HSM runs there with paging off and must still fetch the
 * instruction right after it writes satp (see boot/head.S).
 *
 * Must be called from the higher half with the bootstrap tables active.
 */
void paging_init(uint64_t dtb_va, uint64_t boot_phys_base,
                 uint64_t initrd_start, uint64_t initrd_end);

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

/*
 * paging_satp - satp value selecting the kernel root (Sv39, ASID 0).
 *
 * Used by the boot hart to hand the kernel address space to secondary
 * harts started through SBI HSM.
 */
uint64_t paging_satp(void);

/* Physical address of the active root table for this CPU (0 for none). */
phys_addr_t paging_current_dir_phys(void);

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
 * User address space.
 *
 * Sv39 virtual addresses are 39-bit and sign-extended.  The lower
 * canonical half is [0, 0x4000000000) (root index 0..255): user space.
 * The upper half (root index 256..511) holds the direct map and the
 * kernel image.  A user address space is a private Sv39 root whose
 * entries 256..511 are copied from the kernel root and whose entries
 * 0..255 are private.
 */
#define USER_TOP 0x4000000000ULL

/*
 * map_user_page() adds V, U, A and D for accessible mappings and
 * adds R when W is requested. Zero permissions select PROT_NONE.
 */
#define PAGING_PAGE_R (1ULL << 1)
#define PAGING_PAGE_W (1ULL << 2)
#define PAGING_PAGE_X (1ULL << 3)

/*
 * paging_switch - Load an address space
 * @dir_phys: Sv39 root physical address, or 0 for the kernel root
 *
 * Writes satp and flushes the TLB (sfence.vma), and keeps this CPU's
 * page_dir/page_dir_phys fields in sync.  Skips both when the target is
 * already active on this CPU.
 */
void paging_switch(phys_addr_t dir_phys);

/*
 * paging_create_user_dir - Allocate a fresh user address space
 *
 * Returns the physical address of a zeroed Sv39 root whose upper half is
 * shared with the kernel root, or 0 on failure.
 */
phys_addr_t paging_create_user_dir(void);

/*
 * paging_clone_dir - Copy a user address space (fork)
 * @src_phys: Sv39 root to copy, or 0 for the kernel root (its user half)
 *
 * Returns a new root with every user leaf eagerly copied into fresh PMM
 * frames (same flags) and the kernel half shared.  Returns 0 on failure,
 * after destroying anything partially built.
 */
phys_addr_t paging_clone_dir(phys_addr_t src_phys, const vma_t *src_vmas);

/*
 * paging_destroy_dir - Free a user address space
 * @dir_phys: Root from paging_create_user_dir()
 *
 * Frees every user page table and user frame reachable from root
 * entries 0..255, then the root frame itself.  Never touches the shared
 * kernel half.  A no-op for 0 (the kernel address space); refuses to
 * destroy the kernel root or the currently active directory.
 */
void paging_destroy_dir(phys_addr_t dir_phys);

/*
 * map_user_page - Install one user leaf in the active address space
 * @vaddr: user virtual address (must be below USER_TOP)
 * @paddr: physical frame
 * @flags: PAGING_PAGE_R/W/X
 *
 * Returns 0 on success, -1 on OOM or invalid/duplicate mapping.
 */
int map_user_page(uint64_t vaddr, uint64_t paddr, uint64_t flags);

/*
 * paging_user_range_ok - Validate a user-supplied buffer
 *
 * The Sv39 equivalent of the i386 check: walks the active user root page
 * by page and requires a present U=1 leaf for the whole range, readable
 * for a copy-from-user and writable for a copy-to-user.  The range must
 * stay below USER_TOP (the lower canonical half), checked with the
 * subtraction form so a wrapped addr + len can never pass.  len == 0 is
 * trivially valid.  No allocation, no side effects.
 */
bool paging_user_range_ok(uintptr_t addr, size_t len, bool write);

/*
 * paging_user_page_phys - Translate a user address to its physical address
 * @vaddr: user virtual address
 * @paddr: receives the physical address (page frame + page offset)
 *
 * Walks the active Sv39 root and requires a present U=1 leaf PTE for the
 * page containing @vaddr.  Used by the futex layer to key wait queues by
 * physical memory, so threads and processes sharing a page meet on the
 * same key regardless of the virtual address each of them uses.
 *
 * Returns true on success, false when @vaddr is outside user space, not
 * mapped, or not user-accessible.
 */
bool paging_user_page_phys(uintptr_t vaddr, phys_addr_t *paddr);

/*
 * Resident user bytes of the address space rooted at @dir_phys (0 = the
 * kernel directory).  Walks the given Sv39 root instead of the active
 * one, so PROC_VM can inspect another process; superpage leaves are
 * counted as their full page span.
 */
uint64_t paging_user_rss(phys_addr_t dir_phys);

/*
 * paging_user_range_free - Check that a user range is entirely unmapped
 *
 * Requires a range below USER_TOP with no mapped or protected leaves.
 * Used by shm_map() before installing shared pages.
 */
bool paging_user_range_free(uintptr_t addr, size_t len);

/*
 * paging_user_range_in_bounds - Check that a user range fits below USER_TOP
 *
 * Only the architectural limit is checked; nothing is said about whether
 * the range is mapped.  Used by mmap/munmap/mprotect.
 */
bool paging_user_range_in_bounds(uintptr_t addr, size_t len);

/*
 * paging_user_unmap_range_free - Clear user PTEs and free their frames
 * @dir_phys: Sv39 root, or 0 for the kernel root
 * @vaddr: page-aligned start
 * @len: number of bytes
 *
 * Like paging_user_unmap_range() but every retained leaf frame is returned
 * to the PMM.  Only for anonymous mappings; never for shm-backed pages.
 */
void paging_user_unmap_range_free(phys_addr_t dir_phys, uintptr_t vaddr,
                                  size_t len);

/*
 * paging_user_protect - Rewrite leaf permissions
 * @dir_phys: Sv39 root, or 0 for the kernel root
 * @vaddr: page-aligned start
 * @len: number of bytes
 * @prot: bit 0 read, bit 1 write, bit 2 exec (the user PROT_* values)
 *
 * PROT_NONE retains the frame address with V clear and an RSW marker.
 * Both U-mode access and S-mode usercopy fault until access is restored.
 */
void paging_user_protect(phys_addr_t dir_phys, uintptr_t vaddr, size_t len,
                         uint32_t prot);

/*
 * paging_user_unmap_range - Clear user PTEs for [vaddr, vaddr+len)
 * @dir_phys: Sv39 root, or 0 for the kernel root
 *
 * Clears leaves including PROT_NONE, keeps their data frames, and flushes the
 * TLB.  Used by shm_unmap() and by process_release_mappings() before a
 * directory is freed.
 */
void paging_user_unmap_range(phys_addr_t dir_phys, uintptr_t vaddr, size_t len);

#endif /* __ARCH_RISCV64_PAGING_H */
