// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * riscv64 sigreturn register restore (plan 00 §3.1 step 5).
 *
 * The frame was validated and copied to kernel memory by
 * arch_signal_restore_frame() (arch/riscv64/kernel/signal.c).  The
 * sigcontext prefix (31 GPRs followed by sepc) has exactly the trap
 * frame's layout, so this is a 32-word copy; sstatus, scause and stval are
 * never touched.
 */
#include <arch/trap.h>

.section .text

/*
 * void riscv64_signal_restore(struct trap_frame *f,
 *                             const struct riscv64_sigcontext *sc)
 */
.globl riscv64_signal_restore
.type riscv64_signal_restore, @function
riscv64_signal_restore:
    li      t0, 32
1:
    ld      t1, 0(a1)
    sd      t1, 0(a0)
    addi    a0, a0, 8
    addi    a1, a1, 8
    addi    t0, t0, -1
    bnez    t0, 1b
    ret
.size riscv64_signal_restore, . - riscv64_signal_restore
