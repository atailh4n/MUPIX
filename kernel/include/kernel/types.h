/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef __KERNEL_TYPES_H
#define __KERNEL_TYPES_H

#include <stddef.h>
#include <stdint.h>

/*
 * Physical and virtual addresses are pointer-sized: 32 bits on i386,
 * 64 bits on riscv64.  uintptr_t is compiler-provided (libc/stdint.h),
 * so nothing here has to know which architecture is being built and a
 * physical address can never be truncated on an LP64 target.
 */
typedef uintptr_t phys_addr_t;
typedef uintptr_t virt_addr_t;

#endif // __KERNEL_TYPES_H
