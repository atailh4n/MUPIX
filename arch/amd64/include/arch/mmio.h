// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_MMIO_H
#define ARCH_MMIO_H

#include <stddef.h>
#include <stdint.h>
#include <kernel/types.h>

/*
 * Device MMIO window (amd64): 256 MiB at PML4[384], uncached (PCD|PWT|NX),
 * kernel-only.  Supports full 64-bit physical addresses (including BARs and
 * UEFI GOP framebuffers above 4 GiB).
 */
#define MMIO_WINDOW_BASE 0xFFFFC00000000000ULL
#define MMIO_WINDOW_SIZE 0x0000000010000000ULL /* 256 MiB */

void mmio_init(void);
void *mmio_map(phys_addr_t phys, size_t len, const char *name);
void mmio_unmap(void *ptr, size_t len);

#endif /* ARCH_MMIO_H */
