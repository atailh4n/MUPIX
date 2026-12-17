/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef GDT_H
#define GDT_H

#include <stdint.h>

struct gdt_entry {
    uint16_t limit_low;
    uint16_t base_low;
    uint8_t  base_middle;
    uint8_t  access;
    uint8_t  granularity;
    uint8_t  base_high;
} __attribute__((packed));

struct gdt_ptr {
    uint16_t limit;
    uint32_t base;
} __attribute__((packed));

struct tss_entry {
    uint32_t prev_tss;
    uint32_t esp0;
    uint32_t ss0;
    uint32_t esp1;
    uint32_t ss1;
    uint32_t esp2;
    uint32_t ss2;
    uint32_t cr3;
    uint32_t eip;
    uint32_t eflags;
    uint32_t eax;
    uint32_t ecx;
    uint32_t edx;
    uint32_t ebx;
    uint32_t esp;
    uint32_t ebp;
    uint32_t esi;
    uint32_t edi;
    uint32_t es;
    uint32_t cs;
    uint32_t ss;
    uint32_t ds;
    uint32_t fs;
    uint32_t gs;
    uint32_t ldt;
    uint16_t trap;
    uint16_t iomap_base;
} __attribute__((packed));

struct cpu;

void gdt_init();
void gdt_set_gate(struct gdt_entry *gdt, int32_t num, uint32_t base, uint32_t limit, uint8_t access, uint8_t gran);
void tss_set_stack(uint32_t stack);

/* The LDT (boot LDT at start, per process afterwards) lives in
 * arch/i386/kernel/tls.c; its interface is arch/tls.h. */

/*
 * Per-CPU GDT/TSS support.  gdt_build_cpu() fills a CPU's descriptor
 * (called on the BSP before an AP starts); gdt_load_cpu() loads it, sets
 * %fs to the per-CPU selector and installs the TSS on the executing CPU.
 */
void gdt_build_cpu(struct cpu *c);
void gdt_load_cpu(struct cpu *c);

#endif
