/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef __ARCH_RISCV64_SMP_H
#define __ARCH_RISCV64_SMP_H

#ifndef __ASSEMBLER__
#include <stdint.h>
#endif

/*
 * riscv64 SMP bring-up (arch/riscv64/kernel/smp.c).
 *
 * Secondary harts are started through the SBI HSM extension with paging
 * off.  They enter boot/head.S's ap_entry_stub at an identity (physical)
 * address; the stub reads its entry from the boot parameter table below,
 * switches satp to the kernel root and jumps to the higher-half C entry.
 *
 * The parameter table lives in .boot.data (identity-linked) and is
 * written by the BSP through the direct map.  It is indexed by HART ID
 * because the stub runs before any hartid -> CPU index mapping exists.
 * The layout is shared with head.S, hence plain offsets and a fixed
 * 32-byte stride.
 */

#define AP_PARAM_SHIFT 5
#define AP_PARAM_STRIDE (1u << AP_PARAM_SHIFT)
/* Must equal MAX_HARTS (arch/percpu.h); checked in smp.c. */
#define AP_PARAM_HARTS 8

#define AP_PARAM_SATP      0
#define AP_PARAM_STACK_TOP 8
#define AP_PARAM_ENTRY     16

#ifndef __ASSEMBLER__

struct ap_boot_param
{
    uint64_t satp;
    uint64_t stack_top; /* kernel stack top, higher-half VA */
    uint64_t entry;     /* higher-half C entry */
    uint64_t pad;
};

/* Physical address of the AP parameter table (.boot.data), from head.S. */
extern uint64_t ap_boot_params_pa;
/* Physical (identity) address of ap_entry_stub, from head.S. */
extern uint64_t ap_stub_pa;

/*
 * smp_hart_map_init - Build the hartid -> CPU index mapping from /cpus
 * @boot_hartid: hart running the boot flow (gets CPU index 0).
 *
 * Reads every enabled /cpus child in device-tree order, keeps the boot
 * hart at index 0 and maps the others to 1..MAX_CPUS-1.  Installs tp.
 * Returns the number of mapped CPU slots (including the BSP).
 */
uint32_t smp_hart_map_init(uint64_t boot_hartid);

/*
 * smp_init - Start the mapped secondary harts and wait for them.
 *
 * Called from the boot hart once the scheduler, the heap and the per-hart
 * timer are ready.  Each AP gets its idle task prepared, is started
 * through HSM, and the BSP waits (bounded, in milliseconds) for its
 * online flag.  A hart that fails is reported and skipped.
 */
void smp_init(void);

/* Higher-half C entry of a started hart (called by the boot stub). */
void ap_entry(uint64_t hartid);

#endif /* __ASSEMBLER__ */

#endif /* __ARCH_RISCV64_SMP_H */
