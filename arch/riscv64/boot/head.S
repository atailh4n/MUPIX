/*
 * MUPIX riscv64 entry point.
 *
 * OpenSBI enters S-mode at 0x80200000 (QEMU virt) with:
 *   a0 = hart id
 *   a1 = physical address of the device tree
 * paging disabled and interrupts disabled.
 *
 * Secondary harts must be parked before touching the stack or .bss: they
 * share the same initial state as the boot hart and would otherwise
 * corrupt the boot hart's stack and zeroed data.  R2 will start them
 * properly.
 */

#define BOOT_STACK_SIZE 16384

    .section .text.boot
    .globl _start
_start:
    /* Park every hart except hart 0 before using any shared state. */
    bnez a0, .Lpark

    /* 16-byte aligned boot stack, in .bss. */
    la      sp, boot_stack_top
    andi    sp, sp, -16

    /* Clear .bss between the linker-provided bounds (8-byte aligned). */
    la      t0, __bss_start
    la      t1, __bss_end
    bgeu    t0, t1, .Lbss_done
.Lbss_clear:
    sd      zero, 0(t0)
    addi    t0, t0, 8
    bltu    t0, t1, .Lbss_clear
.Lbss_done:

    /* riscv64_main(hartid, dtb): a0/a1 pass through unchanged. */
    call    riscv64_main

    /* Should not return: park instead. */
.Lhang:
    wfi
    j       .Lhang

.Lpark:
    wfi
    j       .Lpark

    .section .bss
    .align 16
boot_stack:
    .space BOOT_STACK_SIZE
boot_stack_top:
