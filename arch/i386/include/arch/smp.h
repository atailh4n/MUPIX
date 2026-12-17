/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_SMP_H
#define ARCH_SMP_H

#include <stdint.h>

/**
 * SMP bring-up (i386)
 *
 * smp_init() brings every application processor reported by the MADT
 * into a per-CPU idle loop (interrupts enabled, no timer, no task).  It
 * is called once on the BSP after apic_init(); scheduler SMP-safety and
 * running tasks on APs are later work.
 */

/* Real-mode trampoline page: SIPI vector 0x08 -> 0x0800:0x0000 -> 0x8000. */
#define AP_TRAMPOLINE_ADDR  0x8000u
#define AP_TRAMPOLINE_VECTOR 0x08u

void smp_init(void);

#endif // ARCH_SMP_H
