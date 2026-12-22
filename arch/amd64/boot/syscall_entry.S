// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * amd64 fast SYSCALL entry (IA32_LSTAR).
 *
 * On `syscall` from Ring 3:
 *   %rcx = user RIP, %r11 = user RFLAGS, %rsp = user RSP (unchanged!),
 *   IF/DF/TF cleared by IA32_FMASK.
 *
 * We construct the exact same 22-qword struct regs frame as vectors.S so
 * fork(), clone() and execve() work identically for SYSCALL and int 0x80,
 * and return via iretq (avoiding the SYSRET non-canonical RIP hazard).
 */

    .section .text
    .code64
    .globl syscall_entry_64
    .type syscall_entry_64, @function
syscall_entry_64:
    swapgs
    movq    %rsp, %gs:16            /* save user RSP in cpu->user_rsp_scratch */
    movq    %gs:8, %rsp             /* load cpu->kernel_stack_top */

    /* Synthetic hardware iret frame matching struct regs. */
    pushq   $0x1B                   /* ss = GDT_USER_DS */
    pushq   %gs:16                  /* rsp = user RSP */
    pushq   %r11                    /* rflags = user RFLAGS */
    pushq   $0x23                   /* cs = GDT_USER_CS */
    pushq   %rcx                    /* rip = user RIP */
    pushq   $0                      /* err_code */
    pushq   $0x80                   /* int_no */

    /* General-purpose registers in struct regs order. */
    pushq   %rax
    pushq   %rbx
    pushq   %rcx
    pushq   %rdx
    pushq   %rsi
    pushq   %rdi
    pushq   %rbp
    pushq   %r8
    pushq   %r9
    pushq   %r10
    pushq   %r11
    pushq   %r12
    pushq   %r13
    pushq   %r14
    pushq   %r15

    cld
    movq    %rsp, %rdi
    call    amd64_syscall_entry

    /* Deliver a pending signal before returning to Ring 3. */
    movq    %rsp, %rdi
    call    arch_user_return_signal

    popq    %r15
    popq    %r14
    popq    %r13
    popq    %r12
    popq    %r11
    popq    %r10
    popq    %r9
    popq    %r8
    popq    %rbp
    popq    %rdi
    popq    %rsi
    popq    %rdx
    popq    %rcx
    popq    %rbx
    popq    %rax

    cli
    swapgs
    addq    $16, %rsp               /* drop int_no and err_code */
syscall_iret_64:
    iretq
    .size syscall_entry_64, . - syscall_entry_64
