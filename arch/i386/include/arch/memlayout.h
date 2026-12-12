#ifndef ARCH_MEMLAYOUT_H
#define ARCH_MEMLAYOUT_H

#include <stdint.h>

/**
 * Kernel virtual/physical layout (i386, higher half)
 *
 * The kernel is linked at 0xC0100000 and loaded at 0x100000.  All of
 * physical memory is direct-mapped at KERNEL_VIRT_BASE, so a physical
 * address p is reachable at 0xC0000000 + p.  The direct map covers the
 * first 1 GiB of physical address space (see DIRECT_MAP_LIMIT).
 *
 * Every dereference of a physical address must go through
 * phys_to_virt(); the inverse is only valid for direct-map pointers.
 */

#define KERNEL_VIRT_BASE  0xC0000000u
#define KERNEL_PHYS_BASE  0x100000u
#define KERNEL_VIRT_START (KERNEL_VIRT_BASE + KERNEL_PHYS_BASE)

/* Highest physical address the direct map is allowed to describe. */
#define DIRECT_MAP_LIMIT  0x40000000u

/*
 * These are macros rather than functions so they remain constant
 * expressions: static initializers (e.g. the VGA text buffer) use them.
 */
#define phys_to_virt(p) ((void *)(uintptr_t)((uint32_t)(uintptr_t)(p) + KERNEL_VIRT_BASE))
#define virt_to_phys(p) ((uint32_t)(uintptr_t)(p) - KERNEL_VIRT_BASE)

#endif // ARCH_MEMLAYOUT_H
