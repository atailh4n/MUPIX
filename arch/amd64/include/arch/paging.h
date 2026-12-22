// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_AMD64_PAGING_H
#define ARCH_AMD64_PAGING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <kernel/pmm.h>
#include <kernel/types.h>
#include <kernel/vma.h>

/*
 * 4-level x86_64 paging (PML4 -> PDPT -> PD -> PT, 4 KiB user pages,
 * 2 MiB huge pages for the direct map).
 *
 * User space: [0x0000000000001000, USER_TOP) inside PML4[0..255].
 * Kernel space: PML4[256..511] shared across every user address space.
 */

#define USER_TOP 0x00007FFFFFFFE000ULL

/* Architectural PTE flags (x86_64). */
#define PTE_PRESENT (1ULL << 0)
#define PTE_RW      (1ULL << 1)
#define PTE_USER    (1ULL << 2)
#define PTE_PWT     (1ULL << 3)
#define PTE_PCD     (1ULL << 4)
#define PTE_PS      (1ULL << 7)
#define PTE_GLOBAL  (1ULL << 8)
#define PTE_NX      (1ULL << 63)
#define PTE_ADDR_MASK 0x000FFFFFFFFFF000ULL

/* map_user_page() accepts R/W/X. Zero permissions select PROT_NONE. */
#define PAGING_PAGE_R        (1ULL << 1)
#define PAGING_PAGE_W        (1ULL << 2)
#define PAGING_PAGE_X        (1ULL << 3)
#define PAGING_PAGE_UNCACHED (1ULL << 4)

void paging_init(const boot_memmap_t *memmap);
void paging_enable_nx(bool supported);
bool paging_nx_enabled(void);

uint64_t *paging_current_dir(void);
phys_addr_t paging_current_dir_phys(void);
phys_addr_t paging_kernel_dir_phys(void);
phys_addr_t paging_boot_dir_phys(void);

void paging_switch(phys_addr_t dir_phys);

phys_addr_t paging_create_user_dir(void);
phys_addr_t paging_clone_dir(phys_addr_t src_phys, const vma_t *src_vmas);
void paging_destroy_dir(phys_addr_t dir_phys);

int map_user_page(uint64_t vaddr, uint64_t paddr, uint64_t flags);
int paging_map_kernel_page(uint64_t vaddr, uint64_t paddr, uint64_t pte_flags);
void paging_unmap_kernel_page(uint64_t vaddr);

bool paging_user_range_ok(uintptr_t addr, size_t len, bool write);
bool paging_user_page_phys(uintptr_t vaddr, phys_addr_t *paddr);

/*
 * Resident user bytes of the address space rooted at @dir_phys (0 = the
 * kernel directory).  Walks the given PML4 instead of the active CR3, so
 * PROC_VM can inspect another process; huge user leaves are counted as
 * their full page span.
 */
uint64_t paging_user_rss(phys_addr_t dir_phys);
bool paging_user_range_free(uintptr_t addr, size_t len);
bool paging_user_range_in_bounds(uintptr_t addr, size_t len);

void paging_user_unmap_range(phys_addr_t dir_phys, uintptr_t vaddr, size_t len);
void paging_user_unmap_range_free(phys_addr_t dir_phys, uintptr_t vaddr,
                                  size_t len);
void paging_user_protect(phys_addr_t dir_phys, uintptr_t vaddr, size_t len,
                         uint32_t prot);

void paging_tlb_shootdown(void);
uint64_t paging_direct_map_end(void);

#endif /* ARCH_AMD64_PAGING_H */
