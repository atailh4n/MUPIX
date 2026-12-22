// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_RISCV64_SIGNAL_H
#define ARCH_RISCV64_SIGNAL_H

/*
 * riscv64 user signal frame (plan 00 §3.1, S2).
 *
 * On delivery the kernel writes this frame below the interrupted user
 * stack and resumes at the handler:
 *
 *   [sp]      restorer    informational; %ra already holds it
 *   [sp + 8]  signum      informational; the handler gets it in %a0
 *   [sp + 16] sc          saved GPRs, sepc and the old signal mask
 *
 * The handler returns through %ra into the libc trampoline with sp
 * unchanged (riscv `ret` only writes the PC), and the trampoline passes sp
 * to SYS_SIGRETURN.
 *
 * The first 32 words of sc are laid out exactly like struct trap_frame's
 * GPRs followed by sepc (arch/trap.h), so the restore stub is a plain
 * 32-word copy.  sstatus is never part of the frame: sigreturn must not
 * let userland choose SPP/SUM/FS.
 */

#ifndef __ASSEMBLER__
#include <stdint.h>

struct riscv64_sigcontext
{
    uint64_t ra, sp, gp, tp;
    uint64_t t0, t1, t2;
    uint64_t s0, s1;
    uint64_t a0, a1, a2, a3, a4, a5, a6, a7;
    uint64_t s2, s3, s4, s5, s6, s7, s8, s9, s10, s11;
    uint64_t t3, t4, t5, t6;
    uint64_t sepc;
    uint64_t old_mask;
};

struct riscv64_sigframe
{
    uint64_t restorer;
    uint64_t signum;
    struct riscv64_sigcontext sc;
};

struct trap_frame;

/* arch/riscv64/kernel/sigreturn.S: copy the GPR+sepc prefix into @f. */
void riscv64_signal_restore(struct trap_frame *f,
                           const struct riscv64_sigcontext *sc);

#endif /* __ASSEMBLER__ */

#endif /* ARCH_RISCV64_SIGNAL_H */
