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
 * i386 half of signal delivery (plan 00 §3.1, S2).
 *
 * arch_user_return_signal() is called by both return-to-user paths
 * (arch/i386/boot/vectors.S and syscall_entry.S) right before the saved
 * frame is popped.  It hands a Ring-3 frame to the generic
 * signal_deliver(), which decides what to do; arch_signal_setup_frame()
 * below writes the handler frame on the user stack, and
 * arch_signal_restore_frame() parses it back for sigreturn.
 */

_Static_assert(sizeof(struct i386_sigframe) == 56,
               "i386 signal frame has unexpected padding");
_Static_assert(__builtin_offsetof(struct i386_sigcontext, eip) == I386_SC_EIP,
               "I386_SC_EIP out of sync");
_Static_assert(__builtin_offsetof(struct i386_sigcontext, old_mask_lo) ==
                   I386_SC_OLD_MASK_LO,
               "I386_SC_OLD_MASK_LO out of sync");
_Static_assert(__builtin_offsetof(struct regs, edi) == I386_R_EDI,
               "I386_R_EDI out of sync with struct regs");
_Static_assert(__builtin_offsetof(struct regs, eip) == I386_R_EIP,
               "I386_R_EIP out of sync with struct regs");
_Static_assert(__builtin_offsetof(struct regs, useresp) == I386_R_USERESP,
               "I386_R_USERESP out of sync with struct regs");

/* User arithmetic flags only; force IF=1, IOPL=0, DF=0 (as on exec). */
#define I386_SAFE_EFLAGS 0x00000DD5u
#define I386_FORCED_EFLAGS 0x202u

/* Return-path hook: only a frame that came from Ring 3 can take a signal. */
void arch_user_return_signal(struct regs *r)
{
    if (r && (r->cs & 3u) == 3u)
        signal_deliver(r);
}

int arch_signal_setup_frame(struct regs *r, int sig, uintptr_t handler,
                            uintptr_t restorer, sigset_t old_mask)
{
    struct i386_sigframe frame;
    uintptr_t sp;

    if (!r || !signal_valid(sig) || handler == 0 || restorer == 0)
        return -1;

    /*
     * cdecl entry: the handler sees [esp] = return address, so esp must be
     * 12 modulo 16 (what a `call` leaves), keeping SSE operands aligned.
     */
    sp = ((uintptr_t)r->useresp - sizeof(frame)) & ~(uintptr_t)15;
    sp -= 4;

    memset(&frame, 0, sizeof(frame));
    frame.restorer = (uint32_t)restorer;
    frame.signum = (uint32_t)sig;
    frame.sc.edi = r->edi;
    frame.sc.esi = r->esi;
    frame.sc.ebp = r->ebp;
    frame.sc.ebx = r->ebx;
    frame.sc.edx = r->edx;
    frame.sc.ecx = r->ecx;
    frame.sc.eax = r->eax;
    frame.sc.eip = r->eip;
    frame.sc.eflags = r->eflags;
    frame.sc.uesp = r->useresp;
    frame.sc.old_mask_lo = (uint32_t)old_mask;
    frame.sc.old_mask_hi = (uint32_t)(old_mask >> 32);

    if (copy_to_user((void *)sp, &frame, sizeof(frame)) < 0)
        return -1;

    r->useresp = sp;
    r->eip = (uint32_t)handler;
    r->eax = 0;
    /*
     * The handler is compiled C and the SysV ABI expects DF=0; the
     * interrupted value is preserved in the frame for sigreturn.
     */
    r->eflags &= ~0x400u;
    return 0;
}

intptr_t arch_signal_restore_frame(struct regs *r, uintptr_t frame,
                                   sigset_t *old_mask)
{
    struct i386_sigframe sf;
    uintptr_t base;

    if (!r || !old_mask || frame < 4)
        return -EFAULT;

    /* The trampoline passes esp, which points at signum (restorer popped). */
    base = frame - 4;
    if (copy_from_user(&sf, (const void *)base, sizeof(sf)) < 0)
        return -EFAULT;
    if (!signal_frame_signum_valid(sf.signum))
        return -EFAULT;
    if (sf.sc.eip >= arch_user_limit() || sf.sc.uesp >= arch_user_limit())
        return -EFAULT;

    *old_mask = ((sigset_t)sf.sc.old_mask_hi << 32) | sf.sc.old_mask_lo;

    /* Never let a handler's saved flags raise the privilege level. */
    sf.sc.eflags = (sf.sc.eflags & I386_SAFE_EFLAGS) | I386_FORCED_EFLAGS;

    i386_signal_restore(r, &sf.sc);
    return (intptr_t)sf.sc.eax;
}
