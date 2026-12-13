#include <arch/trap.h>

/*
 * Supervisor trap entry.
 *
 * stvec is programmed in direct mode (low two bits zero), so this must
 * be 4-byte aligned.  Every GPR except x0 is saved, then the four CSRs,
 * then C runs with a pointer to the frame.  sret restores sepc and
 * sstatus from the frame.
 *
 * R2 has no user mode, so traps always come from S-mode and the kernel
 * stack is already the right stack.  R3 (user mode) must add the
 * sscratch stack swap here: user traps arrive on the user stack, and
 * the kernel stack pointer would be exchanged with sscratch before the
 * frame is pushed (and sscratch restored on the way out).
 */

    .section .text
    .globl trap_entry
    .balign 4
trap_entry:
    addi    sp, sp, -TF_SIZE

    sd      x1, TF_RA(sp)
    /* x2 is reconstructed on return; record the pre-trap value. */
    addi    t0, sp, TF_SIZE
    sd      t0, TF_SP(sp)
    sd      x3, TF_GP(sp)
    sd      x4, TF_TP(sp)
    sd      x5, TF_T0(sp)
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

    /* The handler may have advanced sepc (breakpoint, ecall, probe). */
    ld      t0, TF_SEPC(sp)
    csrw    sepc, t0
    ld      t0, TF_SSTATUS(sp)
    csrw    sstatus, t0

    ld      x1, TF_RA(sp)
    ld      x3, TF_GP(sp)
    ld      x4, TF_TP(sp)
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
 * Deliberate breakpoint used by the trap demo.  Keeping it a named
 * symbol lets main print the expected sepc before executing it.
 */
    .globl ebreak_point
ebreak_point:
    ebreak
    ret
