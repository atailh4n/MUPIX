// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/trap.h>

/*
 * Supervisor trap entry / exit.
 *
 * stvec is programmed in direct mode (low two bits zero), so the stubs
 * must be 4-byte aligned.  Every GPR except x0 is saved, then the four
 * CSRs, then C runs with a pointer to the frame.  sret restores sepc and
 * sstatus from the frame.
 *
 * Per-hart entry stubs
 * --------------------
 * tp is the per-CPU pointer in S-mode, but U-mode owns tp (the user
 * thread pointer / TLS).  A trap from U therefore has to restore the
 * kernel tp before any C code reads this_cpu().  At that moment no GPR is
 * free yet, so the hart identity cannot come from a register: stvec is
 * per-hart, and trap_entry_table gives each hart its own stub whose
 * instruction stream carries that hart's CPU index.  The stub builds the
 * frame first, and only then loads tp from cpu_by_index[index].
 *
 * sscratch invariant
 * ------------------
 *  - In U-mode sscratch holds this task's kernel stack pointer.
 *  - In S-mode sscratch is ZERO (except for the few instructions just
 *    before sret to U-mode).
 *
 * Why zero and not SPP?
 * ---------------------
 * Deciding "did this trap come from U or S?" normally reads sstatus.SPP,
 * but doing that needs a scratch GPR, and every GPR still holds a live
 * user value at that point (clobbering one would need a stack to save it
 * on -- which is exactly what we do not have yet in the U case).
 * Instead the swap itself is the test, exactly like Linux's RISC-V entry:
 *
 *     csrrw t0, sscratch, t0     # t0 <- sscratch, sscratch <- old t0
 *     bnez  t0, from_u
 *
 * From U, sscratch is the (non-zero) kernel stack pointer, so t0 becomes
 * that pointer and the user t0 is safe in sscratch.  From S, sscratch is
 * zero, so t0 becomes zero and the swap is undone immediately -- no GPR
 * value is ever lost.  SPP is still what the C handler uses (it is saved
 * in the frame) to decide user vs. kernel semantics.
 *
 * The frame is 16-byte aligned: kernel stack tops are 16-byte aligned
 * and TF_SIZE is a multiple of 16.
 */

/*
 * One hart's entry point.  The U-mode prologue differs per hart only in
 * the final two instructions that reload tp; everything else is shared
 * with the S-mode path and the restore code.
 */
.macro TRAP_ENTRY_STUB n
    .balign 4
trap_entry_\n:
    csrrw   t0, sscratch, t0
    bnez    t0, .Lfrom_u_\n

    /* ---- from S-mode: undo the probe swap, t0 is intact ---- */
    csrrw   t0, sscratch, t0
    addi    sp, sp, -TF_SIZE
    sd      x5, TF_T0(sp)
    sd      x4, TF_TP(sp)
    addi    t0, sp, TF_SIZE
    sd      t0, TF_SP(sp)
    j       .Lsave

.Lfrom_u_\n:
    /*
     * t0 = kernel stack pointer, sscratch = user t0, sp = user sp.
     * Park the user sp just below the stack top (the slot is reused for
     * stval once it has been moved into the frame), then switch stacks.
     */
    sd      sp, -8(t0)
    mv      sp, t0
    addi    sp, sp, -TF_SIZE

    ld      t0, TF_SIZE-8(sp)       /* parked user sp */
    sd      t0, TF_SP(sp)
    sd      x4, TF_TP(sp)           /* user tp */
    csrr    t0, sscratch            /* user t0 */
    sd      t0, TF_T0(sp)
    csrw    sscratch, zero         /* canonical while in S-mode */

    /* tp is free now: load this hart's descriptor (cpu_by_index[n]). */
    la      tp, cpu_by_index + (\n * 8)
    ld      tp, 0(tp)

    j       .Lsave
.endm

    .section .text
    .irp n, 0, 1, 2, 3, 4, 5, 6, 7
    TRAP_ENTRY_STUB \n
    .endr

.Lsave:
    sd      x1, TF_RA(sp)
    sd      x3, TF_GP(sp)
    sd      x6, TF_T1(sp)
    sd      x7, TF_T2(sp)
    sd      x8, TF_S0(sp)
    sd      x9, TF_S1(sp)
    sd      x10, TF_A0(sp)
    sd      x11, TF_A1(sp)
    sd      x12, TF_A2(sp)
    sd      x13, TF_A3(sp)
    sd      x14, TF_A4(sp)
    sd      x15, TF_A5(sp)
    sd      x16, TF_A6(sp)
    sd      x17, TF_A7(sp)
    sd      x18, TF_S2(sp)
    sd      x19, TF_S3(sp)
    sd      x20, TF_S4(sp)
    sd      x21, TF_S5(sp)
    sd      x22, TF_S6(sp)
    sd      x23, TF_S7(sp)
    sd      x24, TF_S8(sp)
    sd      x25, TF_S9(sp)
    sd      x26, TF_S10(sp)
    sd      x27, TF_S11(sp)
    sd      x28, TF_T3(sp)
    sd      x29, TF_T4(sp)
    sd      x30, TF_T5(sp)
    sd      x31, TF_T6(sp)

    /* t0 (x5) is saved, use it as scratch for the CSRs. */
    csrr    t0, sepc
    sd      t0, TF_SEPC(sp)
    csrr    t0, sstatus
    sd      t0, TF_SSTATUS(sp)
    csrr    t0, scause
    sd      t0, TF_SCAUSE(sp)
    csrr    t0, stval
    sd      t0, TF_STVAL(sp)

    mv      a0, sp
    call    trap_handler

    /*
     * Resume point shared with arch_resume_user_frame() below: sp points
     * at a trap frame and the return path derives everything from it.
     */
.Lrestore_frame:
    /*
     * Deliver pending signals before the user context is restored.
     * SPP in the saved sstatus says whether this returns to U-mode.
     */
    ld      t0, TF_SSTATUS(sp)
    andi    t0, t0, 0x100          /* SSTATUS_SPP */
    bnez    t0, .Lno_signal_deliver
    mv      a0, sp
    call    signal_deliver
.Lno_signal_deliver:
    /* The handler may have advanced sepc (breakpoint, ecall, probe). */
    ld      t0, TF_SEPC(sp)
    csrw    sepc, t0
    ld      t1, TF_SSTATUS(sp)
    csrw    sstatus, t1
    andi    t1, t1, 0x100          /* SSTATUS_SPP */
    bnez    t1, .Lreturn_s

    /* ---- return to U-mode ---- */

    /*
     * Restore the task's floating-point context and set sstatus.FS.
     * s0 only holds a frame pointer across the call: its user value is
     * still in the frame and is reloaded below.  Interrupts are off
     * (frame SIE = 0), so nothing can switch tasks until sret.
     */
    mv      s0, sp
    mv      a0, sp
    call    fpu_restore_user
    mv      sp, s0

    ld      x1, TF_RA(sp)
    ld      x3, TF_GP(sp)
    ld      x4, TF_TP(sp)
    ld      x6, TF_T1(sp)
    ld      x7, TF_T2(sp)
    ld      x8, TF_S0(sp)
    ld      x9, TF_S1(sp)
    ld      x10, TF_A0(sp)
    ld      x11, TF_A1(sp)
    ld      x12, TF_A2(sp)
    ld      x13, TF_A3(sp)
    ld      x14, TF_A4(sp)
    ld      x15, TF_A5(sp)
    ld      x16, TF_A6(sp)
    ld      x17, TF_A7(sp)
    ld      x18, TF_S2(sp)
    ld      x19, TF_S3(sp)
    ld      x20, TF_S4(sp)
    ld      x21, TF_S5(sp)
    ld      x22, TF_S6(sp)
    ld      x23, TF_S7(sp)
    ld      x24, TF_S8(sp)
    ld      x25, TF_S9(sp)
    ld      x26, TF_S10(sp)
    ld      x27, TF_S11(sp)
    ld      x28, TF_T3(sp)
    ld      x29, TF_T4(sp)
    ld      x30, TF_T5(sp)
    ld      x31, TF_T6(sp)

    /* t0 is the last GPR: stage the user sp in sscratch, restore t0,
     * drop the frame, then swap sp/sscratch back. */
    ld      t0, TF_SP(sp)
    csrw    sscratch, t0
    ld      t0, TF_T0(sp)
    addi    sp, sp, TF_SIZE
    csrrw   sp, sscratch, sp        /* sp = user sp, sscratch = kernel sp */
    sret

.Lreturn_s:
    /*
     * Do NOT reload x4 (tp) from TF_TP(sp): in S-mode tp always points at
     * THIS hart's struct cpu.  If a preempted kernel thread migrated from
     * hart 0 to hart 1, reloading TF_TP would overwrite hart 1's per-CPU
     * pointer with hart 0's!
     */
    ld      x1, TF_RA(sp)
    ld      x3, TF_GP(sp)
    ld      x5, TF_T0(sp)
    ld      x6, TF_T1(sp)
    ld      x7, TF_T2(sp)
    ld      x8, TF_S0(sp)
    ld      x9, TF_S1(sp)
    ld      x10, TF_A0(sp)
    ld      x11, TF_A1(sp)
    ld      x12, TF_A2(sp)
    ld      x13, TF_A3(sp)
    ld      x14, TF_A4(sp)
    ld      x15, TF_A5(sp)
    ld      x16, TF_A6(sp)
    ld      x17, TF_A7(sp)
    ld      x18, TF_S2(sp)
    ld      x19, TF_S3(sp)
    ld      x20, TF_S4(sp)
    ld      x21, TF_S5(sp)
    ld      x22, TF_S6(sp)
    ld      x23, TF_S7(sp)
    ld      x24, TF_S8(sp)
    ld      x25, TF_S9(sp)
    ld      x26, TF_S10(sp)
    ld      x27, TF_S11(sp)
    ld      x28, TF_T3(sp)
    ld      x29, TF_T4(sp)
    ld      x30, TF_T5(sp)
    ld      x31, TF_T6(sp)

    /* Restores x2 exactly: it was sp + TF_SIZE at entry. */
    addi    sp, sp, TF_SIZE
    sret

    /*
     * Per-hart entry points, indexed by CPU index.  Each hart's stvec is
     * set to its own stub (trap_init / ap_entry); the table is what makes
     * the index available to the stub.
     */
    .section .rodata
    .balign 8
    .globl trap_entry_table
trap_entry_table:
    .irp n, 0, 1, 2, 3, 4, 5, 6, 7
    .dword trap_entry_\n
    .endr

    .section .text
/*
 * arch_enter_user(entry, user_sp, kernel_sp)
 *
 * First entry into U-mode from a kernel task.  sstatus is set to
 * SPP=0 (sret goes to U), SPIE=1 (interrupts enabled after sret),
 * SIE=0 (no S interrupt between here and sret) and SUM=0.
 */
    .globl arch_enter_user
    .type arch_enter_user, @function
arch_enter_user:
    /* No interrupt may land between here and sret: sscratch and sp are
     * only valid for U-mode once the setup below is complete. */
    li      t1, 0x2                /* SIE */
    csrrc   zero, sstatus, t1

    csrw    sscratch, a2
    csrw    sepc, a0
    mv      sp, a1

    /* Clear SPP and SUM, then set SPIE. */
    li      t1, 0x40100            /* SPP | SUM */
    csrrc   zero, sstatus, t1
    li      t1, 0x20               /* SPIE */
    csrs    sstatus, t1

    /*
     * A fresh task has no saved FP context: FS = Initial makes the first
     * FP instruction legal and marks Dirty.  (The normal resume path
     * does this in fpu_restore_user.)
     */
    li      t1, 0x6000             /* FS mask */
    csrc    sstatus, t1
    li      t1, 0x2000             /* FS = Initial */
    csrs    sstatus, t1

    /* Clear all user-visible GPRs (including kernel tp) before sret. */
    li      x1, 0
    li      x3, 0
    li      x4, 0
    li      x5, 0
    li      x6, 0
    li      x7, 0
    li      x8, 0
    li      x9, 0
    li      x10, 0
    li      x11, 0
    li      x12, 0
    li      x13, 0
    li      x14, 0
    li      x15, 0
    li      x16, 0
    li      x17, 0
    li      x18, 0
    li      x19, 0
    li      x20, 0
    li      x21, 0
    li      x22, 0
    li      x23, 0
    li      x24, 0
    li      x25, 0
    li      x26, 0
    li      x27, 0
    li      x28, 0
    li      x29, 0
    li      x30, 0
    li      x31, 0

    sret
    .size arch_enter_user, . - arch_enter_user

/*
 * arch_resume_user_frame(frame, kernel_stack_top)
 *
 * Return to U-mode from a frame that was NOT built by a trap on this
 * stack: a forked child's copied frame or execve's fresh image.  The
 * frame is copied to the top of the kernel stack (where a real trap
 * frame lives), then the ordinary .Lrestore_frame/.Lreturn_s path runs.
 * The copy uses registers only.
 *
 * The caller's frame may overlap the destination (it is a local of a
 * function on this same stack), so the copy direction depends on the
 * addresses: forward when the destination is below the source, backward
 * when it is above, exactly like memmove.
 *
 * Never returns.
 */
    .globl arch_resume_user_frame
    .type arch_resume_user_frame, @function
arch_resume_user_frame:
    /* No interrupt may land between the copy and the sret: sstatus and
     * sp are only consistent once the frame is in place. */
    li      t4, 0x2               /* SIE */
    csrrc   zero, sstatus, t4
    addi    a1, a1, -TF_SIZE
    mv      t0, a1
    mv      t1, a0
    li      t2, TF_SIZE
    bgeu    t0, t1, 2f
1:  /* Destination below the source: a forward copy cannot clobber it. */
    ld      t3, 0(t1)
    sd      t3, 0(t0)
    addi    t1, t1, 8
    addi    t0, t0, 8
    addi    t2, t2, -8
    bnez    t2, 1b
    j       3f
2:  /* Destination above the source: copy from the end down. */
    add     t0, t0, t2
    add     t1, t1, t2
4:
    addi    t0, t0, -8
    addi    t1, t1, -8
    ld      t3, 0(t1)
    sd      t3, 0(t0)
    addi    t2, t2, -8
    bnez    t2, 4b
3:
    mv      sp, a1
    j       .Lrestore_frame
    .size arch_resume_user_frame, . - arch_resume_user_frame

/*
 * Deliberate breakpoint used by the trap demo.  Keeping it a named
 * symbol lets main print the expected sepc before executing it.
 */
    .globl ebreak_point
ebreak_point:
    ebreak
    ret
