// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * riscv64 context switch.
 *
 * void switch_to_task(uintptr_t *old_sp, uintptr_t new_sp)
 *
 * The RISC-V calling convention makes ra and s0-s11 callee-saved, so a
 * switch only has to spill those 13 registers.  They are pushed on the
 * outgoing task's kernel stack and the resulting SP is stored through
 * old_sp; the incoming SP is loaded and the same frame is popped.
 *
 * A brand-new task's stack is prepared by task_create() with zeros in
 * s0-s11 and task_bootstrap in the ra slot, so the first `ret` enters
 * task_bootstrap with a normal 16-byte aligned stack.
 */

    .text
    .globl switch_to_task
    .type switch_to_task, @function
switch_to_task:
    addi    sp, sp, -104

    sd      ra,   0(sp)
    sd      s0,   8(sp)
    sd      s1,  16(sp)
    sd      s2,  24(sp)
    sd      s3,  32(sp)
    sd      s4,  40(sp)
    sd      s5,  48(sp)
    sd      s6,  56(sp)
    sd      s7,  64(sp)
    sd      s8,  72(sp)
    sd      s9,  80(sp)
    sd      s10, 88(sp)
    sd      s11, 96(sp)

    sd      sp, 0(a0)          /* old_sp = current SP */

    mv      sp, a1            /* switch stacks */

    /* Never leak sstatus.SUM (bit 18) from an outgoing task to an incoming one. */
    li      t0, 0x40000
    csrrc   zero, sstatus, t0

    ld      ra,   0(sp)
    ld      s0,   8(sp)
    ld      s1,  16(sp)
    ld      s2,  24(sp)
    ld      s3,  32(sp)
    ld      s4,  40(sp)
    ld      s5,  48(sp)
    ld      s6,  56(sp)
    ld      s7,  64(sp)
    ld      s8,  72(sp)
    ld      s9,  80(sp)
    ld      s10, 88(sp)
    ld      s11, 96(sp)

    addi    sp, sp, 104
    ret
    .size switch_to_task, . - switch_to_task
