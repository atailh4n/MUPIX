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
    // ICW1 - Başlatma komutu (Initialization Command Word)
    outb(0x20, 0x11); // Master PIC'i hazırla
    outb(0xA0, 0x11); // Slave PIC'i hazırla

    // ICW2 - Vector Offset (IRQ'lar IDT'de nereye gitsin?)
    outb(0x21, 0x20); // Master IRQ'ları (0-7) -> IDT 32-39'a (0x20-0x27)
    outb(0xA1, 0x28); // Slave IRQ'ları (8-15) -> IDT 40-47'a (0x28-0x2F)

    // ICW3 - Master/Slave bağlantı ayarı
    outb(0x21, 0x04); // Slave PIC, Master'ın 2. pinine bağlı
    outb(0xA1, 0x02); // Slave, kendi kimliğini biliyor (cascade)

    // ICW4 - Ek modlar (8086 modu)
    outb(0x21, 0x01); // 8086 modunda çalış
    outb(0xA1, 0x01);

    // Maskeler - Şimdilik her şeyi açalım (0x00)
    outb(0x21, 0x00);
    outb(0xA1, 0x00);
}

void idt_init() {
    pic_remap();
    extern unsigned int vectors[]; 
    for (int i = 0; i < 256; i++) {
        // vectors[i] artık NASM'daki 'dd vectorX' adresidir.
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

    if (r->int_no == 33) { // Klavye (IRQ1 + 32)
        keyboard_handler();
    }

    // EOI (End of Interrupt) - PIC'e "devam et" de
    if (r->int_no >= 32) {
        if (r->int_no >= 40) outb(0xA0, 0x20); // Slave PIC
        outb(0x20, 0x20); // Master PIC
    }
}