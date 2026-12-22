// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_AMD64_SIGNAL_H
#define ARCH_AMD64_SIGNAL_H

/*
 * amd64 user signal frame (plan 00 §3.1, S2).
 *
 * On delivery the kernel writes this frame below the interrupted user
 * stack and resumes at the handler:
 *
 *   [rsp]      restorer    return address (libc sigreturn trampoline)
 *   [rsp + 8]  signum      informational; the handler gets it in %rdi
 *   [rsp + 16] sc          saved registers and the old signal mask
 *
 * The handler returns into the trampoline with rsp pointing at signum;
 * the trampoline passes rsp to SYS_SIGRETURN.  Offsets are shared by
 * arch/amd64/kernel/signal.c and arch/amd64/boot/sigreturn.S.
 */

/*
 * General-purpose register offsets.  They are identical in struct regs
 * (arch/idt.h) and struct amd64_sigcontext, in the same order, which is
 * what lets the restore stub use one offset for both bases.
 */
#define AMD64_GP_R15 0
#define AMD64_GP_R14 8
#define AMD64_GP_R13 16
#define AMD64_GP_R12 24
#define AMD64_GP_R11 32
#define AMD64_GP_R10 40
#define AMD64_GP_R9  48
#define AMD64_GP_R8  56
#define AMD64_GP_RBP 64
#define AMD64_GP_RDI 72
#define AMD64_GP_RSI 80
#define AMD64_GP_RDX 88
#define AMD64_GP_RCX 96
#define AMD64_GP_RBX 104
#define AMD64_GP_RAX 112

/* struct amd64_sigcontext fields after the general registers. */
#define AMD64_SC_RIP 120
#define AMD64_SC_RFLAGS 128
#define AMD64_SC_RSP 136
#define AMD64_SC_OLD_MASK 144

/* struct regs (arch/idt.h) fields after the general registers. */
#define AMD64_R_RIP 136
#define AMD64_R_RFLAGS 152
#define AMD64_R_RSP 160

#ifndef __ASSEMBLER__
#include <stdint.h>

struct amd64_sigcontext
{
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t rip, rflags, rsp;
    uint64_t old_mask;
};

struct amd64_sigframe
{
    uint64_t restorer;
    uint64_t signum;
    struct amd64_sigcontext sc;
};

struct regs;

/* arch/amd64/boot/sigreturn.S: copy sc into the saved trap frame. */
void amd64_signal_restore(struct regs *r, const struct amd64_sigcontext *sc);

#endif /* __ASSEMBLER__ */

#endif /* ARCH_AMD64_SIGNAL_H */
