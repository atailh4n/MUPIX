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

/*
 * Five-argument form (IPC send): number plus five words, mapped onto the
 * kernel ABI's a0..a4 argument registers.
 *
 * uintptr_t syscall5(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c,
 *                    uintptr_t d, uintptr_t e);
 */
    .globl syscall5
    .type syscall5, @function
syscall5:
    mv      a7, a0
    mv      a0, a1
    mv      a1, a2
    mv      a2, a3
    mv      a3, a4
    mv      a4, a5
    ecall
    ret
    .size syscall5, . - syscall5

/*
 * Six-argument form (send/call): number plus five words, mapped onto the
 * kernel ABI's a0..a5 argument registers.
 *
 * uintptr_t syscall6(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c,
 *                    uintptr_t d, uintptr_t e, uintptr_t f);
 */
    .globl syscall6
    .type syscall6, @function
syscall6:
    mv      a7, a0
    mv      a0, a1
    mv      a1, a2
    mv      a2, a3
    mv      a3, a4
    mv      a4, a5
    mv      a5, a6
    ecall
    ret
    .size syscall6, . - syscall6
