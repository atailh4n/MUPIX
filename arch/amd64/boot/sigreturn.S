// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * amd64 sigreturn register restore (plan 00 §3.1 step 5).
 *
 * The frame was validated and copied to kernel memory by
 * arch_signal_restore_frame() (arch/amd64/kernel/signal.c); this stub
 * only moves the saved words into the trap frame that iretq will pop.
 * Offsets are shared through <arch/signal.h>.
 *
 * %rbx and %rbp hold the two pointers, so they are saved on the stack and
 * restored last (the saved context also restores the user's rbx/rbp).
 */
#include <arch/signal.h>

.code64
.section .text

/*
 * void amd64_signal_restore(struct regs *r, const struct amd64_sigcontext *sc)
 */
.globl amd64_signal_restore
.type amd64_signal_restore, @function
amd64_signal_restore:
    pushq %rbx
    pushq %rbp
    movq %rdi, %rbx                /* r  */
    movq %rsi, %rbp                /* sc */

    movq AMD64_GP_R15(%rbp), %rax
    movq %rax, AMD64_GP_R15(%rbx)
    movq AMD64_GP_R14(%rbp), %rax
    movq %rax, AMD64_GP_R14(%rbx)
    movq AMD64_GP_R13(%rbp), %rax
    movq %rax, AMD64_GP_R13(%rbx)
    movq AMD64_GP_R12(%rbp), %rax
    movq %rax, AMD64_GP_R12(%rbx)
    movq AMD64_GP_R11(%rbp), %rax
    movq %rax, AMD64_GP_R11(%rbx)
    movq AMD64_GP_R10(%rbp), %rax
    movq %rax, AMD64_GP_R10(%rbx)
    movq AMD64_GP_R9(%rbp), %rax
    movq %rax, AMD64_GP_R9(%rbx)
    movq AMD64_GP_R8(%rbp), %rax
    movq %rax, AMD64_GP_R8(%rbx)
    movq AMD64_GP_RDI(%rbp), %rax
    movq %rax, AMD64_GP_RDI(%rbx)
    movq AMD64_GP_RSI(%rbp), %rax
    movq %rax, AMD64_GP_RSI(%rbx)
    movq AMD64_GP_RDX(%rbp), %rax
    movq %rax, AMD64_GP_RDX(%rbx)
    movq AMD64_GP_RCX(%rbp), %rax
    movq %rax, AMD64_GP_RCX(%rbx)
    movq AMD64_GP_RAX(%rbp), %rax
    movq %rax, AMD64_GP_RAX(%rbx)

    movq AMD64_SC_RIP(%rbp), %rax
    movq %rax, AMD64_R_RIP(%rbx)
    movq AMD64_SC_RFLAGS(%rbp), %rax
    movq %rax, AMD64_R_RFLAGS(%rbx)
    movq AMD64_SC_RSP(%rbp), %rax
    movq %rax, AMD64_R_RSP(%rbx)

    movq AMD64_GP_RBX(%rbp), %rax
    movq %rax, AMD64_GP_RBX(%rbx)
    movq AMD64_GP_RBP(%rbp), %rax
    movq %rax, AMD64_GP_RBP(%rbx)

    popq %rbp
    popq %rbx
    ret
.size amd64_signal_restore, . - amd64_signal_restore
