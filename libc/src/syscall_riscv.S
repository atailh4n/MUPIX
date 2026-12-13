/*
 * riscv64 raw syscall entry (the counterpart of syscall.c's int 0x80).
 *
 * MUPIX ABI: number in a7, up to six arguments in a0..a5, result in a0.
 * The libc wrapper takes four words (number plus three arguments), so
 * only a0..a2 carry arguments here.
 *
 * uintptr_t syscall(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c);
 */
    .section .text
    .globl syscall
    .type syscall, @function
syscall:
    mv      a7, a0
    mv      a0, a1
    mv      a1, a2
    mv      a2, a3
    ecall
    ret
    .size syscall, . - syscall
