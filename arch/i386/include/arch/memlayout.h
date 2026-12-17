/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_MEMLAYOUT_H
#define ARCH_MEMLAYOUT_H

#include <stdint.h>

/**
 * Kernel virtual/physical layout (i386, higher half)
 *
 * The kernel is linked at 0xC0100000 and loaded at 0x100000.  All of
 * physical memory is direct-mapped at KERNEL_VIRT_BASE, so a physical
 * address p is reachable at 0xC0000000 + p.  The direct map covers the
 * first 896 MiB of physical address space (see DIRECT_MAP_LIMIT).
 *
 * The kernel half is split between that direct map (PDE 768..991) and a
 * device MMIO window at 0xF8000000..0xFFFFFFFF (PDE 992..1023, see
 * arch/mmio.h).  This is the classic 32-bit "RAM window + device window"
 * trade-off: reserving 128 MiB of the 1 GiB kernel half for uncached
 * device registers costs 128 MiB of addressable RAM, but LAPIC/IOAPIC
 * (0xFEE00000/0xFEC00000) and other PCI MMIO BARs are far above any
 * amount of RAM a 32-bit direct map could cover.
 *
 * Every dereference of a physical address must go through
 * phys_to_virt(); the inverse is only valid for direct-map pointers.
 * Device registers are not in the direct map: map them with mmio_map().
 */

#define KERNEL_VIRT_BASE  0xC0000000u
#define KERNEL_PHYS_BASE  0x100000u
#define KERNEL_VIRT_START (KERNEL_VIRT_BASE + KERNEL_PHYS_BASE)

/*
 * Highest physical address the direct map is allowed to describe:
 * 896 MiB.  The remaining 128 MiB of the kernel half is the device
 * MMIO window (arch/mmio.h).  RAM above this limit is not managed by
 * the PMM and is reported as unmanaged.
 */
#define DIRECT_MAP_LIMIT  0x38000000u

/*
 * These are macros rather than functions so they remain constant
 * expressions: static initializers (e.g. the VGA text buffer) use them.
 */
#define phys_to_virt(p) ((void *)(uintptr_t)((uint32_t)(uintptr_t)(p) + KERNEL_VIRT_BASE))
#define virt_to_phys(p) ((uint32_t)(uintptr_t)(p) - KERNEL_VIRT_BASE)

/*
 * Physical bounds of the loaded kernel image.  On i386 the image is in the
 * direct map, so the virtual linker symbols convert with virt_to_phys().
 */
extern uint8_t __kernel_start;
extern uint8_t __kernel_end;

static inline uintptr_t arch_kernel_phys_start(void)
{
    return virt_to_phys(&__kernel_start);
}

static inline uintptr_t arch_kernel_phys_end(void)
{
    return virt_to_phys(&__kernel_end);
}

#endif // ARCH_MEMLAYOUT_H
