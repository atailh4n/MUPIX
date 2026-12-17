/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef __ARCH_RISCV64_TRAP_H
#define __ARCH_RISCV64_TRAP_H

#ifndef __ASSEMBLER__
#include <stdint.h>
#endif

/*
 * Supervisor trap frame.
 *
 * trap_entry saves every GPR it could have interrupted (all of them
 * except x0) plus the four CSRs a trap clobbers, on the current kernel
 * stack, and restores them around sret.
 *
 * The offsets are macros so trap_entry.S (which is preprocessed by
 * clang) and C share one definition; the static assertions below keep
 * the struct and the assembly in sync.
 */

#define TF_RA      0
#define TF_SP      8
#define TF_GP      16
#define TF_TP      24
#define TF_T0      32
#define TF_T1      40
#define TF_T2      48
#define TF_S0      56
#define TF_S1      64
#define TF_A0      72
#define TF_A1      80
#define TF_A2      88
#define TF_A3      96
#define TF_A4      104
#define TF_A5      112
#define TF_A6      120
#define TF_A7      128
#define TF_S2      136
#define TF_S3      144
#define TF_S4      152
#define TF_S5      160
#define TF_S6      168
#define TF_S7      176
#define TF_S8      184
#define TF_S9      192
#define TF_S10     200
#define TF_S11     208
#define TF_T3      216
#define TF_T4      224
#define TF_T5      232
#define TF_T6      240
#define TF_SEPC    248
#define TF_SSTATUS 256
#define TF_SCAUSE  264
#define TF_STVAL   272

/* 35 slots of 8 bytes, rounded up to keep sp 16-byte aligned. */
#define TF_SIZE    288

#ifndef __ASSEMBLER__

struct trap_frame
{
    uint64_t ra, sp, gp, tp;
    uint64_t t0, t1, t2;
    uint64_t s0, s1;
    uint64_t a0, a1, a2, a3, a4, a5, a6, a7;
    uint64_t s2, s3, s4, s5, s6, s7, s8, s9, s10, s11;
    uint64_t t3, t4, t5, t6;
    uint64_t sepc, sstatus, scause, stval;
};

_Static_assert(sizeof(struct trap_frame) == TF_STVAL + 8,
               "trap frame has unexpected padding");
_Static_assert(__builtin_offsetof(struct trap_frame, sepc) == TF_SEPC,
               "TF_SEPC out of sync with struct trap_frame");
_Static_assert(__builtin_offsetof(struct trap_frame, sstatus) == TF_SSTATUS,
               "TF_SSTATUS out of sync with struct trap_frame");
_Static_assert(__builtin_offsetof(struct trap_frame, scause) == TF_SCAUSE,
               "TF_SCAUSE out of sync with struct trap_frame");
_Static_assert(__builtin_offsetof(struct trap_frame, stval) == TF_STVAL,
               "TF_STVAL out of sync with struct trap_frame");

/* sstatus bits used by the trap and user-entry code. */
#define SSTATUS_SIE  (1ULL << 1)
#define SSTATUS_SPIE (1ULL << 5)
#define SSTATUS_SPP  (1ULL << 8)
#define SSTATUS_SUM  (1ULL << 18)

/*
 * sstatus.FS (bits 13-14): the floating-point state machine.
 *
 *   Off     no FP state; any FP instruction (and F CSR access) traps
 *   Initial registers are not initialised; first FP instruction is legal
 *   Clean   registers match memory; a write marks Dirty
 *   Dirty   registers changed since the last save
 *
 * The kernel is lp64 and never touches FP registers, so FS is Off the
 * whole time it runs.  User FP state is saved lazily on the U-mode trap
 * boundary and restored just before sret (arch/riscv64/kernel/trap.c).
 */
#define SSTATUS_FS_SHIFT 13
#define SSTATUS_FS_MASK  (3ULL << SSTATUS_FS_SHIFT)
#define SSTATUS_FS_OFF   (0ULL << SSTATUS_FS_SHIFT)
#define SSTATUS_FS_INITIAL (1ULL << SSTATUS_FS_SHIFT)
#define SSTATUS_FS_CLEAN (2ULL << SSTATUS_FS_SHIFT)
#define SSTATUS_FS_DIRTY (3ULL << SSTATUS_FS_SHIFT)

/* scause: interrupt bit and the exception/interrupt codes we handle. */
#define SCAUSE_INTERRUPT (1ULL << 63)
#define SCAUSE_CODE(cause) ((cause) & ~SCAUSE_INTERRUPT)

#define EXC_INSTRUCTION_MISALIGNED 0
#define EXC_INSTRUCTION_FAULT      1
#define EXC_ILLEGAL_INSTRUCTION    2
#define EXC_BREAKPOINT            3
#define EXC_LOAD_MISALIGNED        4
#define EXC_LOAD_FAULT            5
#define EXC_STORE_MISALIGNED       6
#define EXC_STORE_FAULT           7
#define EXC_ECALL_U               8
#define EXC_ECALL_S               9
#define EXC_INSTRUCTION_PAGE_FAULT 12
#define EXC_LOAD_PAGE_FAULT       13
#define EXC_STORE_PAGE_FAULT      15

#define IRQ_S_TIMER 5

/*
 * Saved user floating-point context (the payload of fpu_state_t.raw,
 * kernel/sched.h).  f holds f0-f31, fcsr the control/status register.
 */
struct fpu_frame
{
    uint64_t f[32];
    uint32_t fcsr;
};

void trap_init(void);
void trap_handler(struct trap_frame *frame);

/*
 * fpu_restore_user - Load the current task's FP context before sret
 *
 * Called from the U-mode return path in trap_entry.S after sstatus has
 * been restored, with interrupts disabled.  Sets FS = Clean when the task
 * has a saved context (reloading it), or FS = Initial for a fresh task.
 */
void fpu_restore_user(struct trap_frame *frame);

#endif /* __ASSEMBLER__ */

#endif /* __ARCH_RISCV64_TRAP_H */
