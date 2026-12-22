// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/gdt.h>
#include <arch/percpu.h>
#include <string.h>

static void set_gdt_entry(struct gdt_entry *e, uint8_t access, uint8_t flags)
{
    e->limit_low = 0xFFFF;
    e->base_low = 0;
    e->base_middle = 0;
    e->access = access;
    e->granularity = (uint8_t)((flags & 0xF0u) | 0x0Fu);
    e->base_high = 0;
}

static void set_tss_descriptor(struct gdt_entry *slot, uint64_t base,
                               uint32_t limit)
{
    struct gdt_tss_entry tss_desc;

    memset(&tss_desc, 0, sizeof(tss_desc));
    tss_desc.limit_low = (uint16_t)(limit & 0xFFFFu);
    tss_desc.base_low = (uint16_t)(base & 0xFFFFu);
    tss_desc.base_mid1 = (uint8_t)((base >> 16) & 0xFFu);
    /* Present | DPL 0 | 64-bit available TSS (type 0x9). */
    tss_desc.access = 0x89u;
    tss_desc.granularity = (uint8_t)((limit >> 16) & 0x0Fu);
    tss_desc.base_mid2 = (uint8_t)((base >> 24) & 0xFFu);
    tss_desc.base_high = (uint32_t)(base >> 32);
    tss_desc.reserved = 0;

    memcpy(slot, &tss_desc, sizeof(tss_desc));
}

void gdt_init_cpu(struct cpu *c)
{
    memset(c->gdt, 0, sizeof(c->gdt));
    memset(&c->tss, 0, sizeof(c->tss));

    /*
     * Selector layout matching IA32_STAR:
     *   0x00: null
     *   0x08: kernel code64 (L=1, D=0, DPL=0)
     *   0x10: kernel data   (DPL=0)
     *   0x18: user data     (DPL=3 -> 0x1B)
     *   0x20: user code64   (L=1, D=0, DPL=3 -> 0x23)
     *   0x28..0x30: 64-bit TSS (16 bytes)
     */
    set_gdt_entry(&c->gdt[1], 0x9Au, 0xA0u); /* kernel CS64 */
    set_gdt_entry(&c->gdt[2], 0x92u, 0xC0u); /* kernel DS */
    set_gdt_entry(&c->gdt[3], 0xF2u, 0xC0u); /* user DS */
    set_gdt_entry(&c->gdt[4], 0xFAu, 0xA0u); /* user CS64 */

    c->tss.rsp0 = c->kernel_stack_top;
    c->tss.ist1 = (uintptr_t)(c->df_stack + sizeof(c->df_stack));
    c->tss.ist2 = (uintptr_t)(c->nmi_stack + sizeof(c->nmi_stack));
    c->tss.ist3 = (uintptr_t)(c->mc_stack + sizeof(c->mc_stack));
    /* No I/O permission bitmap: Ring 3 port I/O always traps with #GP. */
    c->tss.iomap_base = sizeof(struct tss_entry);

    set_tss_descriptor(&c->gdt[5], (uint64_t)(uintptr_t)&c->tss,
                       (uint32_t)(sizeof(struct tss_entry) - 1));

    c->gdt_ptr.limit = (uint16_t)(sizeof(c->gdt) - 1);
    c->gdt_ptr.base = (uint64_t)(uintptr_t)c->gdt;

    __asm__ volatile(
        "lgdt (%0)\n\t"
        "pushq $0x08\n\t"
        "leaq 1f(%%rip), %%rax\n\t"
        "pushq %%rax\n\t"
        "lretq\n\t"
        "1:\n\t"
        "movw $0x10, %%ax\n\t"
        "movw %%ax, %%ds\n\t"
        "movw %%ax, %%es\n\t"
        "movw %%ax, %%ss\n\t"
        "movw $0x28, %%ax\n\t"
        "ltr %%ax\n\t"
        :
        : "r"(&c->gdt_ptr)
        : "rax", "memory");

    /* Re-assert GS_BASE after segment reload so this_cpu() stays valid. */
    percpu_load_cpu(c);
}

void gdt_init(void)
{
    gdt_init_cpu(&cpus[0]);
}

void tss_set_stack(uintptr_t stack)
{
    struct cpu *c = this_cpu();
    c->tss.rsp0 = (uint64_t)stack;
    c->kernel_stack_top = (uint64_t)stack;
}
