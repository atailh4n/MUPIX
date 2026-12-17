/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef IDT_H
#define IDT_H


struct idt_entry {
    unsigned short base_lo;
    unsigned short sel;        // Code Segment (usually 0x08)
    unsigned char  always0;    // Always 0
    unsigned char  flags;      // Privilege level and type (0x8E - Interrupt Gate)
    unsigned short base_hi;
} __attribute__((packed));

struct idt_ptr {
    unsigned short limit;
    unsigned int base;
} __attribute__((packed));

extern unsigned int vectors[]; // Address list created in Assembly
extern struct idt_entry idt[256];
extern struct idt_ptr idtp;

struct regs {
    unsigned int gs, fs, es, ds;                         /* Pushed last */
    unsigned int edi, esi, ebp, esp, ebx, edx, ecx, eax; /* pusha order */
    unsigned int int_no, err_code;                       /* Pushed by our macro */
    unsigned int eip, cs, eflags, useresp, ss;           /* Pushed by CPU */
} __attribute__((packed));

void idt_init();
void idt_set_gate(unsigned char num, unsigned long base, unsigned short sel, unsigned char flags);

#endif // IDT_H
