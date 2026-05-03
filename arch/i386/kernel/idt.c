#include <arch/idt.h>
#include <arch/io.h>
#include <stdlib.h>
#include <arch/vga.h>
#include <arch/keyboard.h>
#include <stdint.h>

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
    uint32_t divisor = 1193180 / frequency;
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
    asm volatile("sti");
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
extern void task_yield();

void interrupt_handler(struct regs *r)
{
    if (r->int_no == 14)
    {
        uint32_t cr2;
        asm volatile("mov %%cr2, %0" : "=r"(cr2));
        kprint("PAGE FAULT CR2: ", RED, 0);
        kprint_hex(cr2, RED);
        kprint("\nERR CODE: ", RED, 0);
        kprint_hex(r->err_code, RED);
        kprint("\n", RED, 1);
        asm volatile("cli; hlt");
    }

    if (r->int_no < 32)
    {
        const char *name = (r->int_no <= 18) ? exception_names[r->int_no] : "Reserved";
        asm volatile("cli");
        kprint("CPU EXCEPTION #", RED, 0);
        kprint_hex(r->int_no, RED);
        kprint(" (", RED, 0);
        kprint((char *)name, RED, 0);
        kprint(")\n", RED, 1);
        asm volatile("hlt");
        for (;;)
            ;
    }

    if (r->int_no >= 32 && r->int_no <= 47)
    {
        switch (r->int_no)
        {
        case IRQ0:
            task_yield();
            break;
        case IRQ1:
            keyboard_handler(r);
            break;
        }

        if (r->int_no >= 40)
            outb(PIC2_CMD, PIC_EOI);
        outb(PIC1_CMD, PIC_EOI);
    }
}
