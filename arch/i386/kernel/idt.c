#include <arch/idt.h>
#include <arch/io.h>
#include <arch/apic.h>
#include <arch/lapic.h>
#include <kernel/kmsg.h>
#include <arch/vga.h>
#include <arch/keyboard.h>
#include <stdint.h>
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
};

#define IRQ0 32
#define IRQ1 33
#define PIC1_CMD 0x20
#define PIC2_CMD 0xA0
#define PIC_EOI 0x20

extern void keyboard_handler(struct regs *r);

void interrupt_handler(struct regs *r)
{
    /*
     * Spurious LAPIC interrupt: the in-service bit was never set, so it
     * must NOT be EOI'd (Intel SDM Vol. 3, "Spurious Interrupt").
     */
    if (r->int_no == LAPIC_SPURIOUS_VECTOR)
        return;

    if (r->int_no == 14)
    {
        vm_handle_fault(r);
        return;
    }

    if (r->int_no < 32)
    {
        const char *name = (r->int_no <= 18) ? exception_names[r->int_no] : "Reserved";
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

            sched_tick();
            return;

        case IRQ1:
            keyboard_handler(r);
            break;
        default:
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
