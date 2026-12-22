// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdint.h>
#include <arch/console.h>
#include <arch/percpu.h>
#include <arch/sbi.h>
#include <arch/trap.h>
#include <arch/timer.h>
#include <arch/user.h>
#include <kernel/errno.h>
#include <kernel/ex_table.h>
#include <kernel/panic.h>
#include <kernel/sched.h>
#include <kernel/syscall.h>
#include <kernel/task.h>

extern uint64_t trap_entry_table[];

void trap_init(void)
{
    /*
     * Direct mode (the low two bits of stvec are zero).  Each hart gets
     * its own stub: the stub carries the CPU index that a trap from
     * U-mode needs to restore tp (see trap_entry.S).
     */
    asm volatile("csrw stvec, %0"
                 :
                 : "r"(trap_entry_table[this_cpu()->index])
                 : "memory");
}

static const char *exception_name(uint64_t code)
{
    switch (code)
    {
    case EXC_INSTRUCTION_MISALIGNED: return "instruction address misaligned";
    case EXC_INSTRUCTION_FAULT:      return "instruction access fault";
    case EXC_ILLEGAL_INSTRUCTION:    return "illegal instruction";
    case EXC_BREAKPOINT:             return "breakpoint";
    case EXC_LOAD_MISALIGNED:        return "load address misaligned";
    case EXC_LOAD_FAULT:             return "load access fault";
    case EXC_STORE_MISALIGNED:       return "store address misaligned";
    case EXC_STORE_FAULT:            return "store access fault";
    case EXC_ECALL_U:               return "ecall from U-mode";
    case EXC_ECALL_S:               return "ecall from S-mode";
    case EXC_INSTRUCTION_PAGE_FAULT: return "instruction page fault";
    case EXC_LOAD_PAGE_FAULT:        return "load page fault";
    case EXC_STORE_PAGE_FAULT:       return "store page fault";
    default:                        return "unknown exception";
    }
}

static void print_trap(struct trap_frame *f)
{
    console_puts("[trap] hart ");
    console_putdec64(this_cpu()->hartid);
    console_puts(", from ");
    /* sstatus.SPP: 1 = trapped from S-mode, 0 = from U-mode. */
    console_puts((f->sstatus & SSTATUS_SPP) ? "S-mode" : "U-mode");
    console_putc('\n');

    console_puts("[trap] scause  = ");
    console_puthex(f->scause);
    console_puts(" (");
    console_puts(exception_name(SCAUSE_CODE(f->scause)));
    console_puts(")\n");

    console_puts("[trap] sepc    = ");
    console_puthex(f->sepc);
    console_putc('\n');

    console_puts("[trap] stval   = ");
    console_puthex(f->stval);
    console_putc('\n');

    console_puts("[trap] sstatus = ");
    console_puthex(f->sstatus);
    console_putc('\n');
}

static int from_user(struct trap_frame *f)
{
    return (f->sstatus & SSTATUS_SPP) == 0;
}

/* ------------------------------------------------------------------ */
/* Floating-point context (lazy, sstatus.FS)                          */
/* ------------------------------------------------------------------ */

/*
 * The kernel is lp64 and never executes an FP instruction: these
 * helpers are the ONLY place F/D instructions appear, and only while
 * sstatus.FS != Off.  The C compiler cannot have a live F register
 * across the inline asm below (it has no floating-point values to keep
 * there), so the asm does not list f0-f31 as clobbers.
 */
static struct fpu_frame *fpu_area(sched_task_t *t)
{
    return (struct fpu_frame *)fpu_state_data(&t->fpu);
}

static uint64_t sstatus_read(void)
{
    uint64_t v;

    asm volatile("csrr %0, sstatus" : "=r"(v));
    return v;
}

/* Set FS (read-modify-write of just the FS field). */
static void sstatus_set_fs(uint64_t fs)
{
    asm volatile("csrc sstatus, %0" : : "r"(SSTATUS_FS_MASK) : "memory");
    if (fs != SSTATUS_FS_OFF)
        asm volatile("csrs sstatus, %0" : : "r"(fs) : "memory");
}

static void fpu_save(struct fpu_frame *a)
{
    uint32_t fcsr;

    asm volatile(
        "fsd f0, 0(%0)\n"
        "fsd f1, 8(%0)\n"
        "fsd f2, 16(%0)\n"
        "fsd f3, 24(%0)\n"
        "fsd f4, 32(%0)\n"
        "fsd f5, 40(%0)\n"
        "fsd f6, 48(%0)\n"
        "fsd f7, 56(%0)\n"
        "fsd f8, 64(%0)\n"
        "fsd f9, 72(%0)\n"
        "fsd f10, 80(%0)\n"
        "fsd f11, 88(%0)\n"
        "fsd f12, 96(%0)\n"
        "fsd f13, 104(%0)\n"
        "fsd f14, 112(%0)\n"
        "fsd f15, 120(%0)\n"
        "fsd f16, 128(%0)\n"
        "fsd f17, 136(%0)\n"
        "fsd f18, 144(%0)\n"
        "fsd f19, 152(%0)\n"
        "fsd f20, 160(%0)\n"
        "fsd f21, 168(%0)\n"
        "fsd f22, 176(%0)\n"
        "fsd f23, 184(%0)\n"
        "fsd f24, 192(%0)\n"
        "fsd f25, 200(%0)\n"
        "fsd f26, 208(%0)\n"
        "fsd f27, 216(%0)\n"
        "fsd f28, 224(%0)\n"
        "fsd f29, 232(%0)\n"
        "fsd f30, 240(%0)\n"
        "fsd f31, 248(%0)\n"
        : : "r"(&a->f[0]) : "memory");

    asm volatile("csrr %0, fcsr" : "=r"(fcsr));
    a->fcsr = fcsr;
}

static void fpu_load(const struct fpu_frame *a)
{
    uint32_t fcsr = a->fcsr;

    asm volatile(
        "fld f0, 0(%0)\n"
        "fld f1, 8(%0)\n"
        "fld f2, 16(%0)\n"
        "fld f3, 24(%0)\n"
        "fld f4, 32(%0)\n"
        "fld f5, 40(%0)\n"
        "fld f6, 48(%0)\n"
        "fld f7, 56(%0)\n"
        "fld f8, 64(%0)\n"
        "fld f9, 72(%0)\n"
        "fld f10, 80(%0)\n"
        "fld f11, 88(%0)\n"
        "fld f12, 96(%0)\n"
        "fld f13, 104(%0)\n"
        "fld f14, 112(%0)\n"
        "fld f15, 120(%0)\n"
        "fld f16, 128(%0)\n"
        "fld f17, 136(%0)\n"
        "fld f18, 144(%0)\n"
        "fld f19, 152(%0)\n"
        "fld f20, 160(%0)\n"
        "fld f21, 168(%0)\n"
        "fld f22, 176(%0)\n"
        "fld f23, 184(%0)\n"
        "fld f24, 192(%0)\n"
        "fld f25, 200(%0)\n"
        "fld f26, 208(%0)\n"
        "fld f27, 216(%0)\n"
        "fld f28, 224(%0)\n"
        "fld f29, 232(%0)\n"
        "fld f30, 240(%0)\n"
        "fld f31, 248(%0)\n"
        : : "r"(&a->f[0]) : "memory");

    asm volatile("csrw fcsr, %0" : : "r"(fcsr));
}

/*
 * Trap entry from U-mode: the live FP registers still belong to this
 * task.  Save them when the hardware says they are Dirty, then switch
 * the FP unit off so no kernel code can disturb them.  FS is restored
 * to Initial/Clean on the U-mode return path (fpu_restore_user).
 */
static void fpu_save_user_entry(void)
{
    sched_task_t *t = sched_get_current();
    const uint64_t fs = sstatus_read() & SSTATUS_FS_MASK;

    if (fs == SSTATUS_FS_OFF)
        return;

    if (fs == SSTATUS_FS_DIRTY && t)
    {
        fpu_save(fpu_area(t));
        t->fpu.valid = 1;
    }

    sstatus_set_fs(SSTATUS_FS_OFF);
}

/*
 * U-mode return path (called from trap_entry.S after sstatus is
 * restored, interrupts disabled): give the task its FP context back.
 * A fresh task gets FS = Initial so its first FP instruction works.
 */
/* Zeroed FP frame loaded for fresh/exec'd tasks so f0..f31 & fcsr never leak. */
static const struct fpu_frame fpu_zero_frame;

void fpu_restore_user(struct trap_frame *frame)
{
    sched_task_t *t = sched_get_current();

    (void)frame;

    sstatus_set_fs(SSTATUS_FS_INITIAL);
    if (t && t->fpu.valid)
    {
        fpu_load(fpu_area(t));
        sstatus_set_fs(SSTATUS_FS_CLEAN);
    }
    else
    {
        /* Explicitly clear hardware f0..f31 and fcsr to prevent cross-process leaks. */
        fpu_load(&fpu_zero_frame);
        sstatus_set_fs(SSTATUS_FS_INITIAL);
    }
}

/* ---- arch hooks (arch/task.h) ---- */

void arch_fpu_init(void)
{
    /* Nothing to enable: FS is managed at the trap boundary. */
}

void arch_fpu_switch_out(sched_task_t *out)
{
    (void)out;
}

void arch_fpu_sync(sched_task_t *t)
{
    (void)t;
}

void arch_fpu_exec(sched_task_t *t)
{
    if (t)
        fpu_state_reset(&t->fpu);
}

/*
 * Called from trap_entry with a fully saved frame on the kernel stack.
 * Interrupts are disabled here (sstatus.SIE is cleared on trap entry)
 * and must stay that way: nothing in this handler re-enables them.
 */
static void trap_dispatch(struct trap_frame *f)
{
    uint64_t cause = f->scause;
    uint64_t code = SCAUSE_CODE(cause);
    int user = from_user(f);

    if (cause & SCAUSE_INTERRUPT)
    {
        if (code == IRQ_S_TIMER)
        {
            timer_tick(user);
            return;
        }
        console_puts("[trap] unexpected interrupt ");
        console_putdec64(code);
        console_putc('\n');
        sbi_shutdown();
    }

    if (user)
    {
        switch (code)
        {
        case EXC_ECALL_U:
        {
            /*
             * Syscall ABI: number in a7, arguments in a0..a5, result in
             * a0.  The generic dispatcher owns the table and the
             * implementations; this glue only moves the frame.
             */
            uintptr_t args[6] = {
                (uintptr_t)f->a0, (uintptr_t)f->a1, (uintptr_t)f->a2,
                (uintptr_t)f->a3, (uintptr_t)f->a4, (uintptr_t)f->a5,
            };

            /*
             * fork() is the only consumer of the saved user frame.  The
             * generic field is opaque (struct regs *); on riscv64 it
             * holds a struct trap_frame *.
             *
             * Publish it only around fork: the pointer borrows this
             * kernel stack, while the task reaper kfree()s user_regs.
             * A non-returning syscall (exit, fault, exec) would leave
             * the borrowed pointer behind and the reap would free a
             * stack address.  Interrupts are off in the trap handler,
             * so nothing else can observe the field.
             */
            sched_task_t *current = sched_get_current();
            struct trap_frame *saved = NULL;
            if (f->a7 > 0xFFFFFFFFULL)
            {
                f->a0 = (uint64_t)(int64_t)-ENOSYS;
            }
            else
            {
                const uint32_t nr = (uint32_t)f->a7;
                const int published =
                    current && (nr == SYS_FORK || nr == SYS_CLONE ||
                                nr == SYS_SIGRETURN);

                if (published)
                {
                    saved = (struct trap_frame *)current->user_regs;
                    current->user_regs = (struct regs *)f;
                }

                /*
                 * Enable S-mode interrupts during syscall dispatch so timer
                 * preemption, network/sleep ticks, and cross-hart exit_group
                 * stay responsive.  Disable again before trap return.
                 */
                asm volatile("csrs sstatus, %0" : : "r"(1ULL << 1) : "memory");
                f->a0 = (uint64_t)syscall_dispatch(nr, args);
                asm volatile("csrc sstatus, %0" : : "r"(1ULL << 1) : "memory");

                if (published)
                    current->user_regs = (struct regs *)saved;

                /*
                 * sigreturn has already replaced the frame with the
                 * interrupted context: never advance its sepc.  Every
                 * other ecall returns to the instruction after itself.
                 */
                if (nr == SYS_SIGRETURN)
                    return;
            }

            /*
             * A sibling called exit_group(): this thread was asked to die
             * at a safe point.  The syscall has returned, so no lock is
             * held; exit for good.  Never returns.
             */
            if (current && current->exit_requested)
                sched_exit(current->proc->exit_status);

            /* ecall is 4 bytes on RV64GC (no compressed ecall encoding). */
            f->sepc += 4;
            return;
        }

        case EXC_INSTRUCTION_PAGE_FAULT:
        case EXC_LOAD_PAGE_FAULT:
        case EXC_STORE_PAGE_FAULT:
            /* A user fault kills only that task; the kernel keeps running. */
            user_task_abort(code, f->sepc, f->stval);

        default:
            /*
             * Any other exception from U-mode (illegal instruction,
             * misaligned access, ...) is equally fatal to that task.
             */
            user_task_abort(code, f->sepc, f->stval);
        }
    }

    switch (code)
    {
    case EXC_BREAKPOINT:
    {
        /*
         * Recoverable: skip over the trapping instruction and return.
         * RV64GC allows 16-bit encodings (c.ebreak is 0x9002), so the
         * length comes from the instruction's low bits: 11 means a
         * 32-bit instruction, anything else 16 bits.
         */
        uint16_t half = *(volatile uint16_t *)f->sepc;
        uint64_t len = ((half & 3) == 3) ? 4 : 2;

        console_puts("[trap] ");
        console_puts(exception_name(code));
        console_puts(" at ");
        console_puthex(f->sepc);
        console_puts(", resuming\n");
        f->sepc += len;
        return;
    }

    case EXC_ECALL_S:
        /* SBI ecalls go to M-mode; one reaching S-mode here is a kernel bug. */
        print_trap(f);
        panic("ecall from S-mode");
        break;

    case EXC_INSTRUCTION_PAGE_FAULT:
    case EXC_LOAD_PAGE_FAULT:
    case EXC_STORE_PAGE_FAULT:
    {
        /* Recoverable usercopy fault registered in .ex_table. */
        const uintptr_t fixup = ex_table_lookup((uintptr_t)f->sepc);
        if (fixup != 0)
        {
            f->sepc = (uint64_t)fixup;
            return;
        }
        /* Any other S-mode page fault is a genuine kernel bug. */
        print_trap(f);
        panic("page fault from S-mode");
        break;
    }

    case EXC_ILLEGAL_INSTRUCTION:
        /* The only legal-instruction probe we run is rdtime. */
        if (timer_handle_illegal())
        {
            f->sepc += 4;
            return;
        }
        break;

    default:
        break;
    }

    print_trap(f);
    console_puts("[trap] fatal, shutting down through SBI\n");
    sbi_shutdown();

    for (;;)
        asm volatile("wfi");
}

/*
 * Entry point from trap_entry.S.  A trap from U-mode first parks the
 * task's floating-point state; the return path (trap_entry.S) restores
 * it through fpu_restore_user().
 */
void trap_handler(struct trap_frame *f)
{
    if (from_user(f))
        fpu_save_user_entry();

    trap_dispatch(f);
}
