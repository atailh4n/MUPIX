/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_MMIO_H
#define ARCH_MMIO_H

#include <stddef.h>
#include <kernel/types.h>

/**
 * Device MMIO window (i386)
 *
 * The kernel half of every address space is shared (PDE 768..1023).  The
 * direct map occupies its first 896 MiB (PDE 768..991); the last 128 MiB
 * (PDE 992..1023) is reserved here for uncached device mappings:
 *
 *   0xF8000000 .. 0xFFFFFFFF   MMIO_WINDOW_BASE .. MMIO_WINDOW_LAST
 *
 * mmio_init() pre-allocates the 32 page tables that cover the window in
 * the kernel directory, so a later mmio_map() only fills PTEs -- and every
 * address space (which shares PDE 768..1023) sees the mapping.
 *
 * Mappings are kernel-only, uncacheable (PCD|PWT) and permanent; there is
 * no unmap because device registers live for the life of the kernel.
 */

#define MMIO_WINDOW_BASE 0xF8000000u
#define MMIO_WINDOW_SIZE 0x08000000u /* 128 MiB */
#define MMIO_WINDOW_LAST (MMIO_WINDOW_BASE + MMIO_WINDOW_SIZE - 1u)

/**
 * mmio_init - Reserve the window's page tables in the kernel directory
 *
 * Must run after paging_init() and before any address space is created
 * (paging_create_user_dir() copies the kernel-half PDEs).  Allocates 32
 * page tables (128 KiB of PMM frames).
 */
void mmio_init(void);

/**
 * mmio_map - Map a physical MMIO range into the device window
 * @phys: first physical address (page-aligned down internally)
 * @len:  number of bytes (must be non-zero)
 * @name: short label kept for bookkeeping/debug output
 *
 * Maps every page of the range uncacheable and kernel-only.  Returns the
 * virtual address of the first page plus the offset of @phys within it,
 * or NULL when the window is exhausted, @len is zero/overflows, or the
 * chosen virtual slot is already mapped (no double mapping).
 */
void *mmio_map(phys_addr_t phys, size_t len, const char *name);

#endif // ARCH_MMIO_H
