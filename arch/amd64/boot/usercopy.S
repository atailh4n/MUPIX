// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * amd64 exception-table-protected usercopy routines.
 *
 * Each faulting memory access is recorded as a (fault_rip, fixup_rip) pair
 * of 64-bit addresses in .ex_table; the #PF handler checks ex_table_lookup()
 * before panicking and redirects RIP to the fixup label on user faults.
 */

    .section .text
    .code64

/* int arch_usercopy_raw(void *dst [%rdi], const void *src [%rsi], size_t n [%rdx]) */
    .globl arch_usercopy_raw
    .type arch_usercopy_raw, @function
arch_usercopy_raw:
    movq    %rdx, %rcx
    cld
    testq   %rcx, %rcx
    jz      .Luc_ok

    movq    %rcx, %rax
    shrq    $3, %rcx
    jz      .Luc_tail
.Luc_qword:
    rep     movsq

.Luc_tail:
    movq    %rax, %rcx
    andq    $7, %rcx
    jz      .Luc_ok
.Luc_byte:
    rep     movsb

.Luc_ok:
    xorl    %eax, %eax
    ret

.Luc_fault:
    movl    $-1, %eax
    ret
    .size arch_usercopy_raw, . - arch_usercopy_raw

/* int arch_strncpy_from_user_raw(char *dst [%rdi], const char *src [%rsi], size_t max [%rdx]) */
    .globl arch_strncpy_from_user_raw
    .type arch_strncpy_from_user_raw, @function
arch_strncpy_from_user_raw:
    testq   %rdx, %rdx
    jz      .Lstr_empty
    xorq    %rcx, %rcx
.Lstr_loop:
    cmpq    %rdx, %rcx
    jae     .Lstr_trunc
.Lstr_load:
    movb    (%rsi,%rcx,1), %al
    movb    %al, (%rdi,%rcx,1)
    incq    %rcx
    testb   %al, %al
    jnz     .Lstr_loop
    movl    %ecx, %eax
    ret

.Lstr_trunc:
    movb    $0, -1(%rdi,%rdx,1)
.Lstr_empty:
    movl    $-2, %eax
    ret

.Lstr_fault:
    movl    $-1, %eax
    ret
    .size arch_strncpy_from_user_raw, . - arch_strncpy_from_user_raw

    .section .ex_table, "a"
    .align 8
    .quad .Luc_qword, .Luc_fault
    .quad .Luc_byte,  .Luc_fault
    .quad .Lstr_load, .Lstr_fault
