// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * i386 sigreturn register restore (plan 00 §3.1 step 5).
 *
 * The frame was already validated and copied to kernel memory by
 * arch_signal_restore_frame() (arch/i386/kernel/signal.c), so this stub
 * only moves the saved words into the trap frame that iret will pop.
 * Offsets are shared through <arch/signal.h>.
 */
#include <arch/signal.h>

.code32
.section .text

/*
 * void i386_signal_restore(struct regs *r, const struct i386_sigcontext *sc)
 */
.globl i386_signal_restore
.type i386_signal_restore, @function
i386_signal_restore:
    movl 4(%esp), %edx              /* r  */
    movl 8(%esp), %ecx              /* sc */

    movl I386_SC_EDI(%ecx), %eax
    movl %eax, I386_R_EDI(%edx)
    movl I386_SC_ESI(%ecx), %eax
    movl %eax, I386_R_ESI(%edx)
    movl I386_SC_EBP(%ecx), %eax
    movl %eax, I386_R_EBP(%edx)
    movl I386_SC_EBX(%ecx), %eax
    movl %eax, I386_R_EBX(%edx)
    movl I386_SC_EDX(%ecx), %eax
    movl %eax, I386_R_EDX(%edx)
    movl I386_SC_ECX(%ecx), %eax
    movl %eax, I386_R_ECX(%edx)
    movl I386_SC_EAX(%ecx), %eax
    movl %eax, I386_R_EAX(%edx)
    movl I386_SC_EIP(%ecx), %eax
    movl %eax, I386_R_EIP(%edx)
    movl I386_SC_EFLAGS(%ecx), %eax
    movl %eax, I386_R_EFLAGS(%edx)
    movl I386_SC_UESP(%ecx), %eax
    movl %eax, I386_R_USERESP(%edx)

    ret
.size i386_signal_restore, . - i386_signal_restore
