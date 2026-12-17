// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/console.h>
#include <arch/gdt.h>
#include <arch/percpu.h>
#include <arch/tls.h>
#include <arch/vga.h>


extern void gdt_flush(uint32_t);
extern void tss_flush();

void gdt_set_gate(struct gdt_entry *gdt, int32_t num, uint32_t base, uint32_t limit, uint8_t access, uint8_t gran)
{
    gdt[num].base_low = (base & 0xFFFF);
    gdt[num].base_middle = (base >> 16) & 0xFF;
    gdt[num].base_high = (base >> 24) & 0xFF;

    gdt[num].limit_low = (limit & 0xFFFF);
    gdt[num].granularity = (limit >> 16) & 0x0F;

    gdt[num].granularity |= gran & 0xF0;
    gdt[num].access = access;
}

static void write_tss(struct cpu *c, int32_t num, uint16_t ss0, uint32_t esp0)
{
    struct tss_entry *tss = &c->tss;
    const uint32_t base = (uint32_t)tss;
    const uint32_t limit = sizeof(*tss) - 1;

    /* Present, DPL 0, 32-bit available TSS (0x89), byte granularity. */
    gdt_set_gate(c->gdt, num, base, limit, 0x89, 0x00);

    for (uint32_t i = 0; i < sizeof(*tss); i++)
    {
        ((uint8_t *)tss)[i] = 0;
    }

    tss->ss0 = ss0;
    tss->esp0 = esp0;
    tss->cs = 0x0B;
    tss->ss = tss->ds = tss->es = tss->fs = tss->gs = 0x13;
    /* Place IOPB past the TSS limit so Ring 3 has ZERO raw I/O port access. */
    tss->iomap_base = (uint16_t)sizeof(*tss);
}

void gdt_build_cpu(struct cpu *c)
{
    struct gdt_entry *gdt = c->gdt;

    c->gdt_ptr.limit = (sizeof(struct gdt_entry) * CPU_GDT_ENTRIES) - 1;
    c->gdt_ptr.base = (uint32_t)gdt;

    gdt_set_gate(gdt, 0, 0, 0, 0, 0);                // Null segment
    gdt_set_gate(gdt, 1, 0, 0xFFFFFFFF, 0x9A, 0xCF); // Code segment
    gdt_set_gate(gdt, 2, 0, 0xFFFFFFFF, 0x92, 0xCF); // Data segment
    gdt_set_gate(gdt, 3, 0, 0xFFFFFFFF, 0xFA, 0xCF); // User mode code segment
    gdt_set_gate(gdt, 4, 0, 0xFFFFFFFF, 0xF2, 0xCF); // User mode data segment

    write_tss(c, 5, 0x10, c->kernel_stack_top); // TSS (esp0 is per CPU)

    /* Entry 6: the LDT descriptor, initially the boot LDT.  Each process
     * has its own LDT; arch_ldt_activate() rewrites this entry when the
     * CPU switches to another one (arch/i386/kernel/tls.c). */
    arch_ldt_setup_gdt(gdt);
    /*
     * Entry 7: per-CPU data segment.  Its base is this CPU's descriptor,
     * so %fs:0 reads c->self.  Selector 0x38 (index 7, RPL 0).
     */
    gdt_set_gate(gdt, 7, (uint32_t)c, 0xFFFFF, 0x92, 0xCF);
}

void gdt_load_cpu(struct cpu *c)
{
    /* gdt_flush reloads CS/DS/ES/FS/GS/SS from the new GDT. */
    gdt_flush((uint32_t)&c->gdt_ptr);
    tss_flush();
}

void gdt_init()
{
    gdt_build_cpu(&cpus[0]);
    gdt_load_cpu(&cpus[0]);
    ldt_init();
    console_puts("[OK] gdt init"); console_putc('\n');
}
void tss_set_stack(uint32_t stack)
{
    this_cpu()->tss.esp0 = stack;
}
