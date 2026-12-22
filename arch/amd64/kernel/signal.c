// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <arch/idt.h>
#include <arch/signal.h>
#include <arch/user.h>

#include <kernel/errno.h>
#include <kernel/signal.h>
#include <kernel/syscall.h>

/*
 * amd64 half of signal delivery (plan 00 §3.1, S2).
 *
 * arch_user_return_signal() runs from both return-to-user paths
 * (vectors.S and syscall_entry.S) with the saved frame in %rdi; the
 * generic signal_deliver() decides what happens and
 * arch_signal_setup_frame()/arch_signal_restore_frame() build and parse
 * the user frame.
 */

_Static_assert(sizeof(struct amd64_sigframe) == 168,
               "amd64 signal frame has unexpected padding");
_Static_assert(__builtin_offsetof(struct amd64_sigcontext, rip) == AMD64_SC_RIP,
               "AMD64_SC_RIP out of sync");
_Static_assert(__builtin_offsetof(struct amd64_sigcontext, old_mask) ==
                   AMD64_SC_OLD_MASK,
               "AMD64_SC_OLD_MASK out of sync");
_Static_assert(__builtin_offsetof(struct regs, r15) == AMD64_GP_R15,
               "AMD64_GP_R15 out of sync with struct regs");
_Static_assert(__builtin_offsetof(struct regs, rax) == AMD64_GP_RAX,
               "AMD64_GP_RAX out of sync with struct regs");
_Static_assert(__builtin_offsetof(struct regs, rip) == AMD64_R_RIP,
               "AMD64_R_RIP out of sync with struct regs");
_Static_assert(__builtin_offsetof(struct regs, rflags) == AMD64_R_RFLAGS,
               "AMD64_R_RFLAGS out of sync with struct regs");
_Static_assert(__builtin_offsetof(struct regs, rsp) == AMD64_R_RSP,
               "AMD64_R_RSP out of sync with struct regs");

/* Return-path hook: only a frame that came from Ring 3 can take a signal. */
void arch_user_return_signal(struct regs *r)
{
    if (r && (r->cs & 3u) == 3u)
        signal_deliver(r);
}

int arch_signal_setup_frame(struct regs *r, int sig, uintptr_t handler,
                            uintptr_t restorer, sigset_t old_mask)
{
    struct amd64_sigframe frame;
    uintptr_t sp;

    if (!r || !signal_valid(sig) || handler == 0 || restorer == 0)
        return -1;

    /*
     * Skip the SysV red zone (128 bytes below rsp are live in the
     * interrupted function), then leave rsp % 16 == 8 at handler entry,
     * exactly like after a `call`.
     */
    sp = ((uintptr_t)r->rsp - 128 - sizeof(frame)) & ~(uintptr_t)15;
    sp -= 8;

    memset(&frame, 0, sizeof(frame));
    frame.restorer = restorer;
    frame.signum = (uint64_t)sig;
    frame.sc.r15 = r->r15;
    frame.sc.r14 = r->r14;
    frame.sc.r13 = r->r13;
    frame.sc.r12 = r->r12;
    frame.sc.r11 = r->r11;
    frame.sc.r10 = r->r10;
    frame.sc.r9 = r->r9;
    frame.sc.r8 = r->r8;
    frame.sc.rbp = r->rbp;
    frame.sc.rdi = r->rdi;
    frame.sc.rsi = r->rsi;
    frame.sc.rdx = r->rdx;
    frame.sc.rcx = r->rcx;
    frame.sc.rbx = r->rbx;
    frame.sc.rax = r->rax;
    frame.sc.rip = r->rip;
    frame.sc.rflags = r->rflags;
    frame.sc.rsp = r->rsp;
    frame.sc.old_mask = old_mask;

    if (copy_to_user((void *)sp, &frame, sizeof(frame)) < 0)
        return -1;

    r->rsp = sp;
    r->rip = handler;
    r->rdi = (uint64_t)sig;
    /*
     * The handler is compiled C and the SysV ABI expects DF=0; the
     * interrupted value is preserved in the frame for sigreturn.
     */
    r->rflags &= ~0x400ULL;
    return 0;
}

intptr_t arch_signal_restore_frame(struct regs *r, uintptr_t frame,
                                   sigset_t *old_mask)
{
    struct amd64_sigframe sf;
    uintptr_t base;

    if (!r || !old_mask || frame < 8)
        return -EFAULT;

    /* The trampoline passes rsp, which points at signum (restorer popped). */
    base = frame - 8;
    if (copy_from_user(&sf, (const void *)base, sizeof(sf)) < 0)
        return -EFAULT;
    if (!signal_frame_signum_valid(sf.signum))
        return -EFAULT;
    if (sf.sc.rip >= arch_user_limit() || sf.sc.rsp >= arch_user_limit())
        return -EFAULT;

    *old_mask = sf.sc.old_mask;

    /* Drop IOPL/NT and force IF: a handler's saved flags grant nothing. */
    sf.sc.rflags = (sf.sc.rflags & ~0x3000ULL) | 0x202ULL;

    amd64_signal_restore(r, &sf.sc);
    return (intptr_t)sf.sc.rax;
}
