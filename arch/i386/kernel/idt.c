#include <arch/idt.h>
#include <arch/io.h>
#include <stdlib.h>
#include <arch/vga.h>
#include <arch/keyboard.h>

struct idt_entry idt[256];
struct idt_ptr idtp;

void idt_set_gate(unsigned char num, unsigned long base, unsigned short sel, unsigned char flags) {
    idt[num].base_lo = (base & 0xFFFF);
    idt[num].base_hi = (base >> 16) & 0xFFFF;
    idt[num].sel = sel;
    idt[num].always0 = 0;
    idt[num].flags = flags;
}

void pic_remap() {
    // ICW1 - Initialization Command Word
    outb(0x20, 0x11); // Prepare Master PIC
    outb(0xA0, 0x11); // Prepare Slave PIC

    // ICW2 - Vector Offset (Where IRQs go in IDT)
    outb(0x21, 0x20); // Master IRQs (0-7) -> IDT 32-39 (0x20-0x27)
    outb(0xA1, 0x28); // Slave IRQs (8-15) -> IDT 40-47 (0x28-0x2F)

    // ICW3 - Master/Slave wiring configuration
    outb(0x21, 0x04); // Slave PIC is connected to Master's pin 2
    outb(0xA1, 0x02); // Slave knows its identity (cascade)

    // ICW4 - Additional modes (8086 mode)
    outb(0x21, 0x01); // Work in 8086 mode
    outb(0xA1, 0x01);

    // Masks - Open everything for now (0x00)
    outb(0x21, 0x00);
    outb(0xA1, 0x00);
}

void idt_init() {
    pic_remap();
    extern unsigned int vectors[]; 
    for (int i = 0; i < 256; i++) {
        // vectors[i] is the address of 'vectorX' from NASM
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

void interrupt_handler(struct regs *r) {
    if (r->int_no < 32) {
        kprint("CPU EXCEPTION! SYSTEM HALTED, CODE INT_H_1.", RED, 1);
        for(;;); // Halt
    }

    if (r->int_no == 33) { // Keyboard (IRQ1 + 32)
        keyboard_handler();
    }

    // EOI (End of Interrupt) - Inform PIC to continue
    if (r->int_no >= 32) {
        if (r->int_no >= 40) outb(0xA0, 0x20); // Slave PIC
        outb(0x20, 0x20); // Master PIC
    }
}
