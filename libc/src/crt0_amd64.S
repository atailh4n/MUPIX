// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * amd64 C runtime startup (System V AMD64 ABI).
 *
 * The kernel enters Ring 3 with:
 *   %rdi = argc, %rsi = argv, %rdx = envp, %rsp 16-byte aligned.
 *
 * Seed __stack_chk_guard via getrandom() before calling main(argc, argv, envp),
 * then pass main's return value to exit().
 */

    .section .text
    .globl _start
    .type _start, @function
_start:
    xorq    %rbp, %rbp

    /* Save argc/argv/envp across getrandom(). */
    movq    %rdi, %r12
    movq    %rsi, %r13
    movq    %rdx, %r14

    /* Keep %rsp 16-byte aligned before CALL (SysV ABI requires %rsp % 16 == 0
     * immediately before CALL so entry sees %rsp % 16 == 8). */
    andq    $-16, %rsp

    leaq    __stack_chk_guard(%rip), %rdi
    movl    $8, %esi
    call    getrandom

    movq    __stack_chk_guard(%rip), %rax
    testq   %rax, %rax
    jnz     .Lguard_ok
    movabsq $0x9e3779b97f4a7c15, %rax
    movq    %rax, __stack_chk_guard(%rip)
.Lguard_ok:

    movq    %r14, %rdi
    call    __libc_init

    movq    %r12, %rdi
    movq    %r13, %rsi
    movq    %r14, %rdx
    call    main

    movl    %eax, %edi
    call    exit

1:  ud2
    jmp     1b
    .size _start, . - _start
