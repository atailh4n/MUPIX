// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <arch/signal.h>
#include <arch/trap.h>
#include <arch/user.h>

#include <kernel/errno.h>
#include <kernel/signal.h>
#include <kernel/syscall.h>

/*
 * riscv64 half of signal delivery (plan 00 §3.1, S2).
 *
 * arch_user_return_signal() is called from the U-mode return path in
 * trap_entry.S before sepc/sstatus are restored from the frame.  The
 * generic signal_deliver() decides what happens; the two functions below
 * build and parse the user frame.
 */

_Static_assert(sizeof(struct riscv64_sigframe) == 280,
               "riscv64 signal frame has unexpected padding");
_Static_assert(__builtin_offsetof(struct riscv64_sigcontext, sepc) == TF_SEPC,
               "sigcontext sepc must mirror the trap frame layout");
_Static_assert(sizeof(struct riscv64_sigcontext) == TF_SEPC + 16,
               "sigcontext must be the GPRs + sepc + old mask");

/* Return-path hook: SPP says whether sret will go back to U-mode. */
void arch_user_return_signal(struct trap_frame *f)
{
    if (f && (f->sstatus & SSTATUS_SPP) == 0)
        signal_deliver((struct regs *)f);
}

int arch_signal_setup_frame(struct regs *rr, int sig, uintptr_t handler,
                            uintptr_t restorer, sigset_t old_mask)
{
    struct trap_frame *f = (struct trap_frame *)rr;
    struct riscv64_sigframe frame;
    uintptr_t sp;

    if (!f || !signal_valid(sig) || handler == 0 || restorer == 0)
        return -1;

    sp = (f->sp - sizeof(frame)) & ~(uintptr_t)15;

    memset(&frame, 0, sizeof(frame));
    frame.restorer = (uint64_t)restorer;
    frame.signum = (uint64_t)sig;
    frame.sc.ra = f->ra;
    frame.sc.sp = f->sp;
    frame.sc.gp = f->gp;
    frame.sc.tp = f->tp;
    frame.sc.t0 = f->t0;
    frame.sc.t1 = f->t1;
    frame.sc.t2 = f->t2;
    frame.sc.s0 = f->s0;
    frame.sc.s1 = f->s1;
    frame.sc.a0 = f->a0;
    frame.sc.a1 = f->a1;
    frame.sc.a2 = f->a2;
    frame.sc.a3 = f->a3;
    frame.sc.a4 = f->a4;
    frame.sc.a5 = f->a5;
    frame.sc.a6 = f->a6;
    frame.sc.a7 = f->a7;
    frame.sc.s2 = f->s2;
    frame.sc.s3 = f->s3;
    frame.sc.s4 = f->s4;
    frame.sc.s5 = f->s5;
    frame.sc.s6 = f->s6;
    frame.sc.s7 = f->s7;
    frame.sc.s8 = f->s8;
    frame.sc.s9 = f->s9;
    frame.sc.s10 = f->s10;
    frame.sc.s11 = f->s11;
    frame.sc.t3 = f->t3;
    frame.sc.t4 = f->t4;
    frame.sc.t5 = f->t5;
    frame.sc.t6 = f->t6;
    frame.sc.sepc = f->sepc;
    frame.sc.old_mask = old_mask;

    if (copy_to_user((void *)sp, &frame, sizeof(frame)) < 0)
        return -1;

    f->sp = sp;
    f->sepc = (uint64_t)handler;
    f->ra = (uint64_t)restorer;
    f->a0 = (uint64_t)sig;
    return 0;
}

intptr_t arch_signal_restore_frame(struct regs *rr, uintptr_t frame,
                                   sigset_t *old_mask)
{
    struct trap_frame *f = (struct trap_frame *)rr;
    struct riscv64_sigframe sf;

    if (!f || !old_mask)
        return -EFAULT;

    /* riscv `ret` leaves sp at the frame base. */
    if (copy_from_user(&sf, (const void *)frame, sizeof(sf)) < 0)
        return -EFAULT;
    if (!signal_frame_signum_valid(sf.signum))
        return -EFAULT;
    if (sf.sc.sp >= arch_user_limit() || sf.sc.sepc >= arch_user_limit())
        return -EFAULT;

    *old_mask = sf.sc.old_mask;

    riscv64_signal_restore(f, &sf.sc);
    return (intptr_t)sf.sc.a0;
}
