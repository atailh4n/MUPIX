// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_PAGING_H
#define ARCH_PAGING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <kernel/pmm.h>
#include <kernel/vma.h>

/* multiboot_info_t: paging_init() only checks for a graphics mode. */
struct multiboot_info;
typedef struct multiboot_info multiboot_info_t;

/**
 * x86 Paging Constants and Functions
 */

#define PAGING_PAGE_PRESENT 0x1
#define PAGING_PAGE_RW      0x2
#define PAGING_PAGE_USER    0x4
#define PAGING_PAGE_PWT     0x8
#define PAGING_PAGE_PCD     0x10
/* Software bit on a non-present leaf that still owns a frame. */
#define PAGING_PAGE_PROT_NONE (1u << 9)

/*
 * The page directory currently loaded in THIS CPU's CR3 (virtual address).
 *
 * SMP: there is no single global directory any more.  Each CPU tracks the
 * directory it has loaded in struct cpu (arch/percpu.h); the kernel half
 * (PDE 768..1023) is shared by every address space, while the user half
 * (PDE 0..767) belongs to the process running on that CPU.
 */
uint32_t *paging_current_dir(void);

/** paging_current_dir_phys - Physical address of this CPU's CR3 value. */
phys_addr_t paging_current_dir_phys(void);

/*
 * SMP / TLB NOTES
 *
 * Every address space shares the kernel half (PDE 768..1023) but has its
 * own directory frame and private user half.  CR3 is therefore per CPU
 * and a context switch writes only the running CPU's CR3 (which flushes
 * that CPU's TLB).
 *
 * There is no TLB shootdown yet, and none is needed under the current
 * rules:
 *  - user page tables are only modified by the task that owns the
 *    address space, and a task runs on exactly one CPU at a time;
 *  - kernel mappings (direct map, kernel image, MMIO window) are static
 *    after boot, so every CPU's copy of the shared half is read-only;
 *  - a destroyed address space's task is not on any CPU (reap waits for
 *    on_cpu == 0), so no CR3 points at it and its tables are private.
 * If any of those rules is broken (e.g. shared writable mappings, COW,
 * or another CPU modifying a live space), TLB shootdown becomes required.
 */

/**
 * paging_init - Build and install the kernel page directory
 * @memmap: Boot memory map; every usable region below DIRECT_MAP_LIMIT
 *          is direct-mapped at KERNEL_VIRT_BASE, plus the first MiB with
 *          the VGA/ROM window uncached.
 * @mb_info: Multiboot info, or NULL.  Only read to know whether the
 *          bootloader set a graphics mode: then the VGA text buffer is
 *          not probed (it is no longer the screen).
 *
 * Replaces the bootstrap directory installed by boot.asm.  Must run
 * after pmm_init().
 */
void paging_init(const boot_memmap_t *memmap, const multiboot_info_t *mb_info);

/**
 * map_page - Low-level page mapping
 * @vaddr: Virtual address
 * @paddr: Physical address
 * @flags: Hardware flags
 *
 * Maps @vaddr in the directory currently loaded in CR3.  User mappings
 * (PAGING_PAGE_USER) must stay below KERNEL_VIRT_BASE.
 * Returns 0 on success, -1 on page-table allocation failure.
 */
int map_page(uint32_t vaddr, uint32_t paddr, uint32_t flags);

/** paging_tlb_shootdown_ipi - Remote CPU handler for TLB shootdown IPI. */
void paging_tlb_shootdown_ipi(void);

/** paging_tlb_shootdown_all - Flush TLBs on all online CPUs (SMP safe). */
void paging_tlb_shootdown_all(void);

/**
 * paging_user_range_ok - Validate a user-supplied buffer
 * @addr: user virtual address
 * @len: number of bytes
 * @write: require write access (copy_to_user), else read access
 *
 * The single authoritative check for pointers that come from ring 3.
 * It walks the directory currently loaded in this CPU's CR3:
 *
 *  - the whole range must stay below KERNEL_VIRT_BASE; the end is checked
 *    with the subtraction form, so a wrapped addr + len can never pass,
 *  - every page the range touches must be present, user-accessible
 *    (PDE and PTE) and, for a write, writable (PDE and PTE),
 *  - len == 0 is trivially OK: nothing is accessed, so there is nothing
 *    to validate (callers may still reject a NULL base themselves).
 *
 * No allocation, no side effects, safe to call from a syscall or a fault
 * handler.  Returns true when the whole range is usable.
 */
bool paging_user_range_ok(uint32_t addr, size_t len, bool write);

/**
 * paging_user_page_phys - Translate a user address to its physical address
 * @vaddr: user virtual address
 * @paddr: receives the physical address (page frame + page offset)
 *
 * Walks the directory currently loaded in this CPU's CR3 and requires a
 * present, user-accessible leaf PTE (the same rule as
 * paging_user_range_ok) for the page containing @vaddr.  Used by the
 * futex layer to key wait queues by physical memory, so that threads and
 * processes sharing a page meet on the same key regardless of the virtual
 * address each of them uses.
 *
 * Returns true on success, false when @vaddr is in the kernel half, not
 * mapped, or not user-accessible.
 */
bool paging_user_page_phys(uintptr_t vaddr, phys_addr_t *paddr);

/**
 * paging_user_rss - Resident user bytes of an address space
 * @dir_phys: physical address of a page directory, or 0 for the kernel one
 *
 * Walks @dir_phys (not necessarily the active CR3) and sums every present,
 * user-accessible leaf mapping.  Used by PROC_VM.rss_bytes on a target
 * process that is not the caller, so it must never touch the caller's CR3.
 * Returns 0 for the kernel directory or a NULL one.
 */
uint64_t paging_user_rss(phys_addr_t dir_phys);

/**
 * paging_user_range_free - Check that a user range is entirely unmapped
 * @addr: user virtual address (page aligned by the caller)
 * @len: number of bytes
 *
 * Requires a range below KERNEL_VIRT_BASE with no mapped or protected
 * leaves. Used by shm_map() before installing shared pages.
 */
bool paging_user_range_free(uint32_t addr, size_t len);

/**
 * paging_user_range_in_bounds - Check that a user range fits in user space
 * @addr: user virtual address
 * @len: number of bytes
 *
 * Only the architectural limit is checked (the whole range must stay below
 * KERNEL_VIRT_BASE); nothing is said about whether it is mapped.  Used by
 * mmap/munmap/mprotect to reject impossible addresses.
 */
bool paging_user_range_in_bounds(uintptr_t addr, size_t len);

/**
 * paging_user_unmap_range_free - Clear user PTEs and free their frames
 * @dir_phys: address space, or 0 for the kernel directory
 * @vaddr: page-aligned start
 * @len: number of bytes
 *
 * Like paging_user_unmap_range() but every retained leaf frame is returned
 * to the PMM.  Used for anonymous mappings (munmap, brk shrink).  Never use
 * it on shm-backed pages: those frames belong to the shared object.
 */
void paging_user_unmap_range_free(phys_addr_t dir_phys, uintptr_t vaddr,
                                  size_t len);

/**
 * paging_user_protect - Rewrite the permission bits of a user range
 * @dir_phys: address space, or 0 for the kernel directory
 * @vaddr: page-aligned start
 * @len: number of bytes
 * @prot: bit 0 read, bit 1 write, bit 2 exec (the user PROT_* values)
 *
 * PROT_NONE clears PRESENT while preserving the frame and cache bits.
 * Both user access and kernel usercopy then fault. i386 lacks NX.
 */
void paging_user_protect(phys_addr_t dir_phys, uintptr_t vaddr, size_t len,
                         uint32_t prot);

/**
 * paging_user_unmap_range - Clear user PTEs for [vaddr, vaddr+len)
 * @dir_phys: address space, or 0 for the kernel directory
 * @vaddr: page-aligned start
 * @len: number of bytes
 *
 * Clears leaves including PROT_NONE, keeps their data frames, and invalidates
 * the TLB for the pages when @dir_phys is the active directory.  Used by
 * shm_unmap() and by process_release_mappings() before a directory is freed.
 */
void paging_user_unmap_range(phys_addr_t dir_phys, uint32_t vaddr, size_t len);

/**
 * paging_user_clear_write - Make a user range read-only
 * @vaddr: start address (rounded down to a page)
 * @len: number of bytes
 *
 * Clears the write bit of every present leaf PTE in the range, in the
 * directory currently loaded in this CPU's CR3, and invalidates the TLB
 * for each page.  Used by the ELF loader for non-writable PT_LOAD
 * segments (W^X).
 *
 * i386 without PAE has no NX bit: the pages stay executable, only the
 * write bit is removed.  riscv64 maps final R/W/X permissions directly
 * from the ELF flags instead.
 */
void paging_user_clear_write(uint32_t vaddr, size_t len);

/**
 * paging_kernel_dir_phys - Physical address of the kernel page directory
 */
phys_addr_t paging_kernel_dir_phys(void);

/**
 * paging_create_user_dir - Allocate a fresh user address space
 *
 * Returns the physical address of a new page directory whose upper half
 * (kernel space, PDE 768..1023) is shared verbatim with the kernel
 * directory and whose lower half is empty and private, or 0 on failure.
 */
phys_addr_t paging_create_user_dir(void);

/**
 * paging_destroy_dir - Free a user address space
 * @dir_phys: Directory from paging_create_user_dir()/paging_clone_dir()
 *
 * Frees every user page table and every user frame in PDE 0..767, then
 * the directory frame itself.  A no-op for 0 (the kernel address space);
 * never touches the shared kernel half or the currently active directory.
 */
void paging_destroy_dir(phys_addr_t dir_phys);

/**
 * paging_clone_dir - Copy a user address space (fork)
 * @src_phys: Source directory, or 0 for the kernel directory
 * @src_vmas: Parent's VMA list (used to skip non-inherited SHM/DEVICE pages)
 *
 * Allocates a new directory and eagerly copies every present user page
 * that does not belong to a SHM or DEVICE VMA, preserving flags.
 * Returns the new physical directory address, or 0 on failure.
 */
phys_addr_t paging_clone_dir(phys_addr_t src_phys, const vma_t *src_vmas);

/**
 * paging_switch - Load an address space into CR3
 * @dir_phys: Directory physical address, or 0 for the kernel directory
 *
 * Updates this CPU's page_dir/page_dir_phys and loads CR3.  Skips the CR3
 * write (and the TLB flush) when the directory is already active here.
 */
void paging_switch(phys_addr_t dir_phys);

#endif
