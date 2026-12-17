// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * riscv64 raw syscall entry (the counterpart of syscall.c's int 0x80).
 * These return the kernel result unchanged; libc/src/errno.c wraps them
 * with the errno translation.
 *
 * MUPIX ABI: number in a7, up to six arguments in a0..a5, result in a0.
 * The libc wrapper takes four words (number plus three arguments), so
 * only a0..a2 carry arguments here.
 *
 * uintptr_t __syscall_raw(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c);
 */
    .section .text
    .globl __syscall_raw
    .type __syscall_raw, @function
__syscall_raw:
    mv      a7, a0
    mv      a0, a1
    mv      a1, a2
    mv      a2, a3
    ecall
    ret
    .size __syscall_raw, . - __syscall_raw

/*
 * Five-argument form (IPC send): number plus five words, mapped onto the
 * kernel ABI's a0..a4 argument registers.
 *
 * uintptr_t __syscall5_raw(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c,
 *                    uintptr_t d, uintptr_t e);
 */
    .globl __syscall5_raw
    .type __syscall5_raw, @function
__syscall5_raw:
    mv      a7, a0
    mv      a0, a1
    mv      a1, a2
    mv      a2, a3
    mv      a3, a4
    mv      a4, a5
    ecall
    ret
    .size __syscall5_raw, . - __syscall5_raw

/*
 * Six-argument form (send/call): number plus five words, mapped onto the
 * kernel ABI's a0..a5 argument registers.
 *
 * uintptr_t __syscall6_raw(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c,
 *                    uintptr_t d, uintptr_t e, uintptr_t f);
 */
    .globl __syscall6_raw
    .type __syscall6_raw, @function
__syscall6_raw:
    mv      a7, a0
    mv      a0, a1
    mv      a1, a2
    mv      a2, a3
    mv      a3, a4
    mv      a4, a5
    mv      a5, a6
    ecall
    ret
    .size __syscall6_raw, . - __syscall6_raw
