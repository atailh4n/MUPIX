#include <arch/idt.h>
#include <arch/io.h>
#include <stdlib.h>
#include <arch/vga.h>
#include <arch/keyboard.h>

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
    // ICW1 - Initialization command
    outb(0x20, 0x11); // Initialize Master PIC
    outb(0xA0, 0x11); // Initialize Slave PIC

    // ICW2 - Vector Offset (Where do IRQs go in IDT?)
    outb(0x21, 0x20); // Master IRQs (0-7) -> IDT 32-39 (0x20-0x27)
    outb(0xA1, 0x28); // Slave IRQs (8-15) -> IDT 40-47 (0x28-0x2F)

    // ICW3 - Master/Slave connection
    outb(0x21, 0x04); // Slave PIC is connected to Master's pin 2
    outb(0xA1, 0x02); // Slave knows its identity (cascade)

    // ICW4 - Additional modes (8086 mode)
    outb(0x21, 0x01); // Work in 8086 mode
    outb(0xA1, 0x01);

    // Masks - Open everything for now (0x00)
    outb(0x21, 0x00);
    outb(0xA1, 0x00);
}

void idt_init()
{
    pic_remap();
    extern unsigned int vectors[];
    for (int i = 0; i < 256; i++)
    {
        // vectors[i] is now the address of 'vectorX' from NASM.
        idt_set_gate(i, vectors[i], 0x08, 0x8E);
    }

    // Register syscall handler
    extern void isr_syscall();
    idt_set_gate(0x80, (unsigned int)isr_syscall, 0x08, 0xEE);

    idtp.limit = (sizeof(struct idt_entry) * 256) - 1;
    idtp.base = (unsigned int)&idt;
    asm volatile("lidt %0" : : "m"(idtp));
    asm volatile("sti");
}

// Exception names table (Intel x86, exceptions 0–18)
static const char *exception_names[] = {
    "Division By Zero",         // 0
    "Debug",                    // 1
    "Non-Maskable Interrupt",   // 2
    "Breakpoint",               // 3
    "Overflow",                 // 4
    "Bound Range Exceeded",     // 5
    "Invalid Opcode",           // 6
    "Device Not Available",     // 7
    "Double Fault",             // 8
    "Coprocessor Seg Overrun",  // 9
    "Invalid TSS",              // 10
    "Segment Not Present",      // 11
    "Stack-Segment Fault",      // 12
    "General Protection Fault", // 13
    "Page Fault",               // 14
    "Reserved",                 // 15
    "x87 FPU Exception",        // 16
    "Alignment Check",          // 17
    "Machine Check",            // 18
};

#define IRQ0 32
#define IRQ1 33 // Keyboard
#define PIC1_CMD 0x20
#define PIC2_CMD 0xA0
#define PIC_EOI 0x20

// Forward declare your keyboard handler
extern void keyboard_handler(struct regs *r);

void interrupt_handler(struct regs *r)
{
    // --- CPU Exceptions (0–31) ---
    if (r->int_no < 32)
    {
        const char *name = (r->int_no <= 18)
                               ? exception_names[r->int_no]
                               : "Reserved";

        asm volatile("cli");

        kprint("CPU EXCEPTION #", RED, 0);
        kprint_hex(r->int_no, RED);
        kprint(" (", RED, 0);
        kprint((char*)name, RED, 0);
        kprint(")\n", RED, 0);

        kprint("EIP: ", RED, 0);
        kprint_hex(r->eip, RED);
        kprint("\n", RED, 0);

        kprint("ESP: ", RED, 0);
        kprint_hex(r->esp, RED);
        kprint("\n", RED, 0);

        kprint("EFLAGS: ", RED, 0);
        kprint_hex(r->eflags, RED);
        kprint("\n", RED, 0);

        kprint("ERR CODE: ", RED, 0);
        kprint_hex(r->err_code, RED);
        kprint("\n", RED, 1);

        for (;;)
            ; // Halt
    }

    // --- Hardware IRQs (32–47) ---
    if (r->int_no >= 32 && r->int_no <= 47)
    {
        switch (r->int_no)
        {
        case IRQ1:
            keyboard_handler(r);
            break;

            // Add more IRQ handlers here as needed
            // case IRQ0: timer_handler(r); break;
        }

        // Send EOI — ALWAYS, even if no handler matched
        if (r->int_no >= 40)
            outb(PIC2_CMD, PIC_EOI); // Slave EOI (IRQ8–15)
        outb(PIC1_CMD, PIC_EOI);     // Master EOI (always)
    }
}
