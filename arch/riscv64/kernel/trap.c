#include <stdint.h>
#include <arch/console.h>
#include <arch/sbi.h>
#include <arch/trap.h>
#include <arch/timer.h>
#include <arch/user.h>
#include <kernel/panic.h>
#include <kernel/sched.h>
#include <kernel/syscall.h>
#include <kernel/task.h>

extern void trap_entry(void);
extern uint64_t boot_hartid;

void trap_init(void)
{
    /* Direct mode: the low two bits of stvec are zero. */
    asm volatile("csrw stvec, %0" : : "r"((uint64_t)trap_entry) : "memory");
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
    console_putdec64(boot_hartid);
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

/*
 * Called from trap_entry with a fully saved frame on the kernel stack.
 * Interrupts are disabled here (sstatus.SIE is cleared on trap entry)
 * and must stay that way: nothing in this handler re-enables them.
 */
void trap_handler(struct trap_frame *f)
{
    uint64_t cause = f->scause;
    uint64_t code = SCAUSE_CODE(cause);
    int user = from_user(f);

    if (cause & SCAUSE_INTERRUPT)
    {
        if (code == IRQ_S_TIMER)
        {
            timer_tick();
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
            const int published = current && (uint32_t)f->a7 == SYS_FORK;

            if (published)
            {
                saved = (struct trap_frame *)current->user_regs;
                current->user_regs = (struct regs *)f;
            }

            f->a0 = (uint64_t)syscall_dispatch((uint32_t)f->a7, args);

            if (published)
                current->user_regs = (struct regs *)saved;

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
        /* Only U-mode faults are recoverable; in the kernel they are fatal. */
        print_trap(f);
        panic("page fault from S-mode");
        break;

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
