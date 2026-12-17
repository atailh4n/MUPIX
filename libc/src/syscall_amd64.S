// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * amd64 raw syscall stubs using the native `syscall` instruction.
 *
 * Kernel ABI (matches Linux x86_64):
 *   %rax = syscall number
 *   %rdi, %rsi, %rdx, %r10, %r8, %r9 = args 0..5
 *   %rax = return value
 *   Clobbered by CPU `syscall`: %rcx (RIP), %r11 (RFLAGS).
 */

    .section .text

/* uintptr_t __syscall_raw(num, a, b, c) */
    .globl __syscall_raw
    .type __syscall_raw, @function
__syscall_raw:
    movq    %rdi, %rax
    movq    %rsi, %rdi
    movq    %rdx, %rsi
    movq    %rcx, %rdx
    syscall
    ret
    .size __syscall_raw, . - __syscall_raw

/* uintptr_t __syscall5_raw(num, a, b, c, d, e) */
    .globl __syscall5_raw
    .type __syscall5_raw, @function
__syscall5_raw:
    movq    %rdi, %rax
    movq    %rsi, %rdi
    movq    %rdx, %rsi
    movq    %rcx, %rdx
    movq    %r8,  %r10
    movq    %r9,  %r8
    syscall
    ret
    .size __syscall5_raw, . - __syscall5_raw

/* uintptr_t __syscall6_raw(num, a, b, c, d, e, f) */
    .globl __syscall6_raw
    .type __syscall6_raw, @function
__syscall6_raw:
    movq    %rdi, %rax
    movq    %rsi, %rdi
    movq    %rdx, %rsi
    movq    %rcx, %rdx
    movq    %r8,  %r10
    movq    %r9,  %r8
    movq    8(%rsp), %r9
    syscall
    ret
    .size __syscall6_raw, . - __syscall6_raw
