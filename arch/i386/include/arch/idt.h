#ifndef IDT_H
#define IDT_H

struct idt_entry {
    unsigned short base_lo;
    unsigned short sel;        // Bizim GDT Code Segment (genelde 0x08)
    unsigned char  always0;    // Her zaman 0
    unsigned char  flags;      // Yetki seviyesi ve tipi (0x8E - Interrupt Gate)
    unsigned short base_hi;
} __attribute__((packed));

struct idt_ptr {
    unsigned short limit;
    unsigned int base;
} __attribute__((packed));

extern unsigned int vectors[]; // Assembly'de oluşturulan adres listesi
extern struct idt_entry idt[256];
extern struct idt_ptr idtp;

struct regs {
    unsigned int gs, fs, es, ds;                         /* En son itilenler */
    unsigned int edi, esi, ebp, esp, ebx, edx, ecx, eax; /* pusha sırası */
    unsigned int int_no, err_code;                       /* Bizim makro */
    unsigned int eip, cs, eflags, useresp, ss;           /* İşlemci */
} __attribute__((packed));

void idt_init();
void idt_set_gate(unsigned char num, unsigned long base, unsigned short sel, unsigned char flags);

#endif // IDT_H
