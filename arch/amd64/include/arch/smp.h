/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_SMP_H
#define ARCH_SMP_H

#include <stdint.h>

#define AP_TRAMPOLINE_ADDR 0x8000u

void smp_init(void);

#endif /* ARCH_SMP_H */
