/*
 * Terminal trap entry for the bring-up kernel.
 *
 * stvec is programmed in direct mode, so this must be 4-byte aligned.
 * The handler never returns: it reports the trap and shuts the machine
 * down through SBI.  A full register frame and sret are R2's job.
 */

    .section .text
    .globl trap_entry
    .align 4
trap_entry:
    csrr    a0, scause
    csrr    a1, sepc
    csrr    a2, stval
    csrr    a3, sstatus
    call    trap_handler
.Ltrap_hang:
    wfi
    j       .Ltrap_hang

/*
 * Deliberate breakpoint used by the trap demo.  Keeping it a named symbol
 * lets main print the expected sepc before executing it.
 */
    .globl ebreak_point
ebreak_point:
    ebreak
    ret
