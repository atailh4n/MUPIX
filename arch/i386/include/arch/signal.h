// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_I386_SIGNAL_H
#define ARCH_I386_SIGNAL_H

/*
 * i386 user signal frame (plan 00 §3.1, S2).
 *
 * When a caught signal is delivered, the kernel writes this frame on the
 * user stack and resumes at the handler:
 *
 *   [esp]      restorer    return address (libc sigreturn trampoline)
 *   [esp + 4]  signum      the handler's int argument (cdecl)
 *   [esp + 8]  sc          saved registers and the old signal mask
 *
 * The handler returns into the trampoline; at that point esp points at
 * signum and the trampoline passes esp to SYS_SIGRETURN.  sigreturn
 * rebuilds the interrupted context from sc.
 *
 * The offsets below are shared by arch/i386/kernel/signal.c (which builds
 * and parses the frame) and arch/i386/boot/sigreturn.S (which restores the
 * registers into the trap frame).  Static assertions in signal.c tie them
 * to struct regs and struct i386_sigcontext.
 */

/* struct i386_sigcontext field offsets. */
#define I386_SC_EDI 0
#define I386_SC_ESI 4
#define I386_SC_EBP 8
#define I386_SC_EBX 12
#define I386_SC_EDX 16
#define I386_SC_ECX 20
#define I386_SC_EAX 24
#define I386_SC_EIP 28
#define I386_SC_EFLAGS 32
#define I386_SC_UESP 36
#define I386_SC_OLD_MASK_LO 40
#define I386_SC_OLD_MASK_HI 44

/* struct regs field offsets (arch/idt.h) written by the restore stub. */
#define I386_R_EDI 16
#define I386_R_ESI 20
#define I386_R_EBP 24
#define I386_R_EBX 32
#define I386_R_EDX 36
#define I386_R_ECX 40
#define I386_R_EAX 44
#define I386_R_EIP 56
#define I386_R_EFLAGS 64
#define I386_R_USERESP 68

#ifndef __ASSEMBLER__
#include <stdint.h>

struct i386_sigcontext
{
    uint32_t edi, esi, ebp, ebx, edx, ecx, eax;
    uint32_t eip, eflags, uesp;
    uint32_t old_mask_lo, old_mask_hi;
};

struct i386_sigframe
{
    uint32_t restorer;
    uint32_t signum;
    struct i386_sigcontext sc;
};

struct regs;

/* arch/i386/boot/sigreturn.S: copy sc into the saved trap frame. */
void i386_signal_restore(struct regs *r, const struct i386_sigcontext *sc);

#endif /* __ASSEMBLER__ */

#endif /* ARCH_I386_SIGNAL_H */
