/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_MEMLAYOUT_H
#define ARCH_MEMLAYOUT_H

/*
 * Host-test fake of <arch/memlayout.h> for kernel/mm/pmm.c.
 *
 * Only the constants/functions the PMM reads are provided; the linker
 * bounds are test-controlled globals implemented in tests/test_pmm.c.
 * The values match the i386 direct-map window so the PMM's clamping and
 * unmanaged-memory accounting can be exercised on the host.
 */

#include <stdint.h>
#include <kernel/types.h>

#define DIRECT_MAP_LIMIT 0x38000000u

phys_addr_t arch_kernel_phys_start(void);
phys_addr_t arch_kernel_phys_end(void);

/* Identity fake: test buffers are handed out as their own "physical" address. */
#define phys_to_virt(p) ((void *)(uintptr_t)(p))
#define virt_to_phys(p) ((phys_addr_t)(uintptr_t)(p))

#endif
