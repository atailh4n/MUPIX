/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_MEMLAYOUT_H
#define ARCH_MEMLAYOUT_H

#include <stdint.h>
#include <arch/paging.h>

/**
 * Kernel virtual/physical layout (riscv64, Sv39 higher half)
 *
 *   direct map : 0xFFFFFFC000000000 + physical
 *   kernel     : 0xFFFFFFFF80000000
 *
 * Every dereference of a physical address goes through the direct map.
 * The direct map covers all of RAM with one 1 GiB leaf per gigabyte, so
 * DIRECT_MAP_LIMIT is the whole usable direct-map window (Sv39 leaves the
 * kernel 256 GiB starting at DIRECT_MAP_BASE).  What actually limits the
 * PMM on riscv64 in this task is the static bitmap: it can describe 1 GiB
 * of managed span, and kernel/mm/pmm.c reports anything above that as
 * unmanaged.
 */

#define DIRECT_MAP_LIMIT 0x4000000000ULL   /* 256 GiB */

#define phys_to_virt(p) \
    ((void *)(uintptr_t)(DIRECT_MAP_BASE + (uint64_t)(uintptr_t)(p)))
#define virt_to_phys(p) \
    ((uintptr_t)((uintptr_t)(p) - DIRECT_MAP_BASE))

/*
 * Physical bounds of the loaded kernel image.  The image is NOT in the
 * direct map (it lives at KERNEL_VIRT_BASE), so these cannot be computed
 * from the linker symbols with virt_to_phys(); the riscv64 implementation
 * combines the runtime physical load base with the virtual image size.
 */
uintptr_t arch_kernel_phys_start(void);
uintptr_t arch_kernel_phys_end(void);

#endif // ARCH_MEMLAYOUT_H
