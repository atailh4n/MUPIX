// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/idt.h>
#include <arch/fpu.h>
#include <arch/io.h>
#include <arch/apic.h>
#include <arch/ioapic.h>
#include <arch/lapic.h>
#include <arch/task.h>
#include <kernel/device.h>
#include <kernel/klog.h>
#include <arch/vga.h>
#include <arch/keyboard.h>
#include <stdint.h>
#include <arch/paging.h>
#include <kernel/console.h>
#include <kernel/sched.h>
#include <kernel/vm.h>
#include <kernel/panic.h>

struct idt_entry idt[256];
struct idt_ptr idtp;

void idt_set_gate(unsigned char num, unsigned long base, unsigned short sel, unsigned char flags)
{
    idt[num].base_lo = (base & 0xFFFF);
    idt[num].base_hi = (base >> 16) & 0xFFFF;
    idt[num].sel = sel;
    idt[num].always0 = 0;
    idt[num].flags = flags;
}

void pic_remap()
{
    outb(0x20, 0x11);
    outb(0xA0, 0x11);
    outb(0x21, 0x20);
    outb(0xA1, 0x28);
    outb(0x21, 0x04);
    outb(0xA1, 0x02);
    outb(0x21, 0x01);
    outb(0xA1, 0x01);
    outb(0x21, 0x00);
    outb(0xA1, 0x00);
}

void timer_init(uint32_t frequency)
{
    const uint32_t divisor = 1193180 / frequency;
    outb(0x43, 0x36); // channel 0, lobyte/hibyte, mode 3
    outb(0x40, divisor & 0xFF);
    outb(0x40, (divisor >> 8) & 0xFF);
}

void idt_init()
{
    pic_remap();
    timer_init(100); // 100Hz
    extern unsigned int vectors[];
    for (int i = 0; i < 256; i++)
    {
        idt_set_gate(i, vectors[i], 0x08, 0x8E);
    }

    extern void isr_syscall();
    idt_set_gate(0x80, (unsigned int)isr_syscall, 0x08, 0xEE);

    idtp.limit = (sizeof(struct idt_entry) * 256) - 1;
    idtp.base = (unsigned int)&idt;

    asm volatile("lidt %0" : : "m"(idtp));
    
    kmsg_emit("[OK] idt init\n", VGA_GREEN);
}

static const char *exception_names[] = {
    "Division By Zero",
    "Debug",
    "Non-Maskable Interrupt",
    "Breakpoint",
    "Overflow",
    "Bound Range Exceeded",
    "Invalid Opcode",
    "Device Not Available",
    "Double Fault",
    "Coprocessor Seg Overrun",
    "Invalid TSS",
    "Segment Not Present",
    "Stack-Segment Fault",
    "General Protection Fault",
    "Page Fault",
    "Reserved",
    "x87 FPU Exception",
    "Alignment Check",
    "Machine Check",
    "SIMD Floating-Point Exception",
    "Virtualization Exception",
};

/*
 * Clean architectural FXSAVE image (FCW = 0x037F, FTW = 0, MXCSR = 0x1F80,
 * ST0..ST7 and XMM0..XMM7 all zero).  Restoring this via FXRSTOR guarantees
 * zero cross-process XMM/x87 register leakage.
 */
static const uint8_t fpu_clean_image[512] __attribute__((aligned(16))) = {
    [0] = 0x7F, [1] = 0x03, /* FCW: all x87 exceptions masked, 64-bit prec */
    [4] = 0x00,             /* FTW: abridged tag word (0 = all empty) */
    [24] = 0x80, [25] = 0x1F, [26] = 0x00, [27] = 0x00, /* MXCSR = 0x1F80 */
};

void fpu_init_live(void)
{
    fpu_fxrstor(fpu_clean_image);
}

#define IRQ0 32
#define IRQ1 33
#define PIC1_CMD 0x20
#define PIC2_CMD 0xA0
#define PIC_EOI 0x20

extern void keyboard_handler(struct regs *r);

/*
 * #NM (vector 7): the first FP/SSE instruction of the incoming task
 * after a context switch.  Clear TS and hand the task its FP state back;
 * a task that never used FP starts from the architectural defaults.
 * The faulting instruction is retried after iret.
 *
 * A kernel-mode #NM is not expected (the kernel is -mno-sse and uses no
 * x87), but clearing TS is the correct minimal response: the kernel may
 * then use the FP unit freely.
 */
static void fpu_device_not_available(struct regs *r)
{
    fpu_clts();

    if ((r->cs & 3) != 3)
        return;

    sched_task_t *t = sched_get_current();
    if (!t)
        return;

    if (t->fpu.valid)
        fpu_fxrstor(fpu_state_data(&t->fpu));
    else
        fpu_init_live();
}

/*
 * Called by sched_schedule() before switch_to_task().  If the outgoing
 * task used FP (TS was cleared by its #NM), save the live state and mark
 * it valid; then arm the lazy switch by setting TS.  A task that never
 * touched FP keeps its (invalid) area untouched.
 */
void arch_fpu_switch_out(sched_task_t *out)
{
    if (out && !(fpu_read_cr0() & CR0_TS))
    {
        fpu_fxsave(fpu_state_data(&out->fpu));
        out->fpu.valid = 1;
    }

    fpu_write_cr0(fpu_read_cr0() | CR0_TS);
}

void interrupt_handler(struct regs *r)
{
    /*
     * Spurious LAPIC interrupt: the in-service bit was never set, so it
     * must NOT be EOI'd (Intel SDM Vol. 3, "Spurious Interrupt").
     */
    if (r->int_no == LAPIC_SPURIOUS_VECTOR)
        return;

    if (r->int_no == LAPIC_TLB_SHOOTDOWN_VECTOR)
    {
        paging_tlb_shootdown_ipi();
        lapic_eoi();
        return;
    }

    if (r->int_no == 14)
    {
        vm_handle_fault(r);
        return;
    }

    if (r->int_no == 7)
    {
        fpu_device_not_available(r);
        return;
    }

    if (r->int_no < 32)
    {
        const uint32_t max_name =
            (uint32_t)(sizeof(exception_names) / sizeof(exception_names[0]));
        const char *name =
            (r->int_no < max_name) ? exception_names[r->int_no] : "Reserved";

        if ((r->cs & 3) == 3)
        {
            const sched_task_t *task = sched_get_current();
            console_puts("[trap] user ");
            console_puts(name);
            console_puts(" in PID 0x");
            console_put_hex(task ? task->pid : 0);
            console_puts(" at EIP 0x");
            console_put_hex(r->eip);
            console_puts("\n");
            sched_exit_group(-1);
        }

        panic(name);
    }

    if (r->int_no >= 32 && r->int_no <= 47)
    {
        switch (r->int_no)
        {
        case IRQ0:
            /*
             * Acknowledge BEFORE the scheduler.  sched_tick() may switch
             * this task out, and it may later resume on another CPU: an
             * EOI must be delivered by the CPU that received the IRQ, so
             * it cannot be deferred across the switch.
             */
            if (apic_enabled())
                lapic_eoi();
            else
                outb(PIC1_CMD, PIC_EOI);

            sched_tick((r->cs & 3) == 3);
            return;

        case IRQ1:
            keyboard_handler(r);
            break;
        default:
            device_irq_dispatch(r->int_no - 32u);
            break;
        }

        /*
         * Announce the end of the interrupt to whichever controller
         * delivered it.  The APIC path uses the LAPIC EOI; the 8259 path
         * is only taken when apic_init() left the PIC in charge.
         */
        if (apic_enabled())
        {
            lapic_eoi();
        }
        else
        {
            if (r->int_no >= 40)
                outb(PIC2_CMD, PIC_EOI);

            outb(PIC1_CMD, PIC_EOI);
        }
    }
}

void arch_device_irq_enable(uint32_t irq)
{
    /* Never alter timer (IRQ0), keyboard (IRQ1) or 8259 cascade (IRQ2). */
    if (irq < 3 || irq >= 16)
        return;

    if (apic_enabled())
    {
        ioapic_route_irq((uint8_t)irq, false);
        return;
    }

    if (irq < 8)
    {
        uint8_t mask = inb(0x21);
        outb(0x21, (uint8_t)(mask & ~(1u << irq)));
    }
    else
    {
        /* Ensure cascade line IRQ2 is unmasked on master PIC as well. */
        uint8_t m = inb(0x21);
        outb(0x21, (uint8_t)(m & ~(1u << 2)));
        uint8_t s = inb(0xA1);
        outb(0xA1, (uint8_t)(s & ~(1u << (irq - 8))));
    }
}

void arch_device_irq_disable(uint32_t irq)
{
    if (irq < 3 || irq >= 16)
        return;

    if (apic_enabled())
    {
        ioapic_route_irq((uint8_t)irq, true);
        return;
    }

    if (irq < 8)
    {
        uint8_t mask = inb(0x21);
        outb(0x21, (uint8_t)(mask | (1u << irq)));
    }
    else
    {
        uint8_t s = inb(0xA1);
        outb(0xA1, (uint8_t)(s | (1u << (irq - 8))));
    }
}
