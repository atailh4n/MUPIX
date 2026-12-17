// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * amd64 cooperative/preemptive kernel context switch.
 *
 * void switch_to_task(uintptr_t *old_sp, uintptr_t new_sp);
 *   %rdi = &old->esp
 *   %rsi = new->esp
 *
 * Saves System V AMD64 callee-saved registers (rbp, rbx, r12..r15) on the
 * outgoing kernel stack and restores them from the incoming stack.
 */

    .section .text
    .code64
    .globl switch_to_task
    .type switch_to_task, @function
switch_to_task:
    pushq   %rbp
    pushq   %rbx
    pushq   %r12
    pushq   %r13
    pushq   %r14
    pushq   %r15

    movq    %rsp, (%rdi)
    movq    %rsi, %rsp

    popq    %r15
    popq    %r14
    popq    %r13
    popq    %r12
    popq    %rbx
    popq    %rbp
    ret
    .size switch_to_task, . - switch_to_task
