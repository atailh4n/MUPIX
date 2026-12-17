/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_INIT_H
#define ARCH_INIT_H

#include <stdint.h>

void arch_init(uint64_t magic, uint64_t mb2_info_phys);
void arch_syscall_init(void);

#endif /* ARCH_INIT_H */
