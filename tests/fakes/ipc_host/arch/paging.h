// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_PAGING_H
#define ARCH_PAGING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <kernel/types.h>

#define PAGING_PAGE_R        (1ULL << 1)
#define PAGING_PAGE_W        (1ULL << 2)
#define PAGING_PAGE_X        (1ULL << 3)
#define PAGING_PAGE_UNCACHED (1ULL << 4)

bool paging_user_range_ok(uintptr_t addr, size_t len, bool write);
bool paging_user_range_free(uintptr_t addr, size_t len);
phys_addr_t paging_current_dir_phys(void);
int map_user_page(uint64_t vaddr, uint64_t paddr, uint64_t flags);
void paging_user_unmap_range(phys_addr_t dir_phys, uintptr_t vaddr, size_t len);

#endif /* ARCH_PAGING_H */
