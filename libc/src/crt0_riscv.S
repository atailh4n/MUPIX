// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * riscv64 C runtime startup (the counterpart of crt0.asm).
 *
 * The kernel enters U-mode with a0 = argc, a1 = argv, a2 = envp and a
 * 16-byte aligned sp pointing at the initial stack, which already holds
 * the argv/envp strings and pointer arrays followed by the auxiliary
 * vector.  argc/argv/envp are handed to main(argc, argv, envp)
 * unchanged (saved across the canary seed); the auxiliary vector that
 * follows the NULL-terminated envp array is published for later use.
 *
 * gp is the small-data anchor: set it under .option norelax so the
 * assembler does not turn `la` into a gp-relative sequence before gp
 * itself is valid.  The kernel is built with -mno-relax, but the userland
 * is not, so this prologue is what makes gp-based relaxation safe.
 */

    .section .text
    .globl _start
    .type _start, @function
_start:
    .option push
    .option norelax
    la      gp, __global_pointer$
    .option pop

    /*
     * Save the kernel's argc/argv/envp (a0/a1/a2) across getrandom,
     * which uses the argument registers itself.
     */
    mv      s0, a0
    mv      s1, a1
    mv      s2, a2

    /*
     * Seed the stack-protector canary before any protected C function:
     * getrandom(&__stack_chk_guard, sizeof(uintptr_t)).  A zero guard
     * would disable the check, so force a non-zero value.
     */
    la      a0, __stack_chk_guard
    li      a1, 8
    call    getrandom
    la      t0, __stack_chk_guard
    ld      t1, 0(t0)
    bnez    t1, .Lguard_ok
    li      t1, 0x9e3779b9
    sd      t1, 0(t0)
.Lguard_ok:

    mv      a0, s2
    call    __libc_init

    mv      a0, s0
    mv      a1, s1
    mv      a2, s2
    call    main

    /* exit(main's return value): flushes stdio, then the exit syscall. */
    call    exit

    /* exit() is noreturn; park if the kernel ever resumed us. */
1:  j       1b
    .size _start, . - _start
