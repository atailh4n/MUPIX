// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_MEMLAYOUT_H
#define ARCH_MEMLAYOUT_H

#include <stdint.h>

/**
 * Kernel virtual/physical layout (amd64, 4-level paging, higher half)
 *
 *   0x0000000000000000 .. 0x00007FFFFFFFE000  User space (lower canonical half)
 *   0xFFFF880000000000 .. 0xFFFF881000000000  Direct map (up to 64 GiB RAM)
 *   0xFFFFC00000000000 .. 0xFFFFC00010000000  Device MMIO window (256 MiB, UC)
 *   0xFFFFFFFF80000000 .. 0xFFFFFFFFFFFFFFFF  Kernel image (-mcmodel=kernel)
 *
 * The kernel is loaded at physical 1 MiB (0x00100000) and linked at
 * KERNEL_VIRT_BASE + physical offset.  Dynamic memory (PMM frames, page
 * tables, kmalloc) is accessed through the direct map at DIRECT_MAP_BASE.
 */

#define KERNEL_VIRT_BASE  0xFFFFFFFF80000000ULL
#define KERNEL_PHYS_BASE  0x0000000000100000ULL
#define KERNEL_VIRT_START (KERNEL_VIRT_BASE + KERNEL_PHYS_BASE)

#define DIRECT_MAP_BASE   0xFFFF880000000000ULL
/* boot.S maps only this range until paging_init switches CR3. */
#define BOOT_DIRECT_MAP_LIMIT 0x100000000ULL
/* Maximum physical RAM managed by the 64 GiB direct map window. */
#define DIRECT_MAP_LIMIT  0x0000001000000000ULL

static inline void *phys_to_virt(uint64_t p)
{
    return (void *)(uintptr_t)(DIRECT_MAP_BASE + p);
}

static inline uint64_t virt_to_phys(const void *p)
{
    const uint64_t va = (uint64_t)(uintptr_t)p;

    if (va >= KERNEL_VIRT_BASE)
        return va - KERNEL_VIRT_BASE;
    if (va >= DIRECT_MAP_BASE)
        return va - DIRECT_MAP_BASE;
    return va;
}

extern uint8_t __kernel_start;
extern uint8_t __kernel_end;
extern uint8_t __boot_phys_start;
extern uint8_t __boot_phys_end;
extern uint8_t __kernel_text_start;
extern uint8_t __kernel_text_end;
extern uint8_t __kernel_rodata_end;

static inline uintptr_t arch_kernel_phys_start(void)
{
    return (uintptr_t)virt_to_phys(&__kernel_start);
}

static inline uintptr_t arch_kernel_phys_end(void)
{
    return (uintptr_t)virt_to_phys(&__kernel_end);
}

#endif /* ARCH_MEMLAYOUT_H */
