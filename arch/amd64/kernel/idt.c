// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/idt.h>
#include <arch/apic.h>
#include <arch/fpu.h>
#include <arch/gdt.h>
#include <arch/io.h>
#include <arch/ioapic.h>
#include <arch/keyboard.h>
#include <arch/lapic.h>
#include <arch/paging.h>
#include <arch/percpu.h>
#include <kernel/console.h>
#include <kernel/device.h>
#include <kernel/ex_table.h>
#include <kernel/panic.h>
#include <kernel/pci.h>
#include <kernel/sched.h>
#include <string.h>

struct idt_entry
{
    uint16_t offset_low;
    uint16_t selector;
    uint8_t ist;
    uint8_t type_attr;
    uint16_t offset_mid;
    uint32_t offset_high;
    uint32_t reserved;
} __attribute__((packed));

struct idt_ptr
{
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

_Static_assert(sizeof(struct idt_entry) == 16, "idt_entry must be 16 bytes");

static struct idt_entry idt[256] __attribute__((aligned(16)));
static struct idt_ptr idtp;
static isr_t handlers[256];

/* Clean architectural FXSAVE image for first-touch Ring-3 FPU/SSE use.
 * Default FCW = 0x037F (offset 0), MXCSR = 0x1F80 (offset 24). */
static const uint8_t fpu_clean_image[FPU_STATE_SIZE] __attribute__((aligned(16))) = {
    [0] = 0x7Fu,
    [1] = 0x03u,
    [24] = 0x80u,
    [25] = 0x1Fu,
};

extern void amd64_syscall_entry(struct regs *r);
extern void paging_tlb_ipi_handler(void);

extern void isr0(void);  extern void isr1(void);  extern void isr2(void);  extern void isr3(void);
extern void isr4(void);  extern void isr5(void);  extern void isr6(void);  extern void isr7(void);
extern void isr8(void);  extern void isr9(void);  extern void isr10(void); extern void isr11(void);
extern void isr12(void); extern void isr13(void); extern void isr14(void); extern void isr15(void);
extern void isr16(void); extern void isr17(void); extern void isr18(void); extern void isr19(void);
extern void isr20(void); extern void isr21(void); extern void isr22(void); extern void isr23(void);
extern void isr24(void); extern void isr25(void); extern void isr26(void); extern void isr27(void);
extern void isr28(void); extern void isr29(void); extern void isr30(void); extern void isr31(void);
extern void isr32(void); extern void isr33(void); extern void isr34(void); extern void isr35(void);
extern void isr36(void); extern void isr37(void); extern void isr38(void); extern void isr39(void);
extern void isr40(void); extern void isr41(void); extern void isr42(void); extern void isr43(void);
extern void isr44(void); extern void isr45(void); extern void isr46(void); extern void isr47(void);
extern void isr48(void);
extern void isr64(void); extern void isr65(void); extern void isr66(void); extern void isr67(void);
extern void isr68(void); extern void isr69(void); extern void isr70(void); extern void isr71(void);
extern void isr72(void); extern void isr73(void); extern void isr74(void); extern void isr75(void);
extern void isr76(void); extern void isr77(void); extern void isr78(void); extern void isr79(void);
extern void isr80(void); extern void isr81(void); extern void isr82(void); extern void isr83(void);
extern void isr84(void); extern void isr85(void); extern void isr86(void); extern void isr87(void);
extern void isr88(void); extern void isr89(void); extern void isr90(void); extern void isr91(void);
extern void isr92(void); extern void isr93(void); extern void isr94(void); extern void isr95(void);
extern void isr128(void); extern void isr254(void); extern void isr255(void);

static void idt_set_gate(uint8_t num, void (*fn)(void), uint8_t ist,
                         uint8_t flags)
{
    const uint64_t addr = (uint64_t)(uintptr_t)fn;
    idt[num].offset_low = (uint16_t)(addr & 0xFFFFu);
    idt[num].selector = GDT_KERNEL_CS;
    idt[num].ist = ist & 0x7u;
    idt[num].type_attr = flags;
    idt[num].offset_mid = (uint16_t)((addr >> 16) & 0xFFFFu);
    idt[num].offset_high = (uint32_t)(addr >> 32);
    idt[num].reserved = 0;
}

static void pic_remap(void)
{
    outb(0x20, 0x11);
    outb(0xA0, 0x11);
    outb(0x21, 0x20); /* master IRQ0..7 -> vectors 32..39 */
    outb(0xA1, 0x28); /* slave  IRQ8..15 -> vectors 40..47 */
    outb(0x21, 0x04);
    outb(0xA1, 0x02);
    outb(0x21, 0x01);
    outb(0xA1, 0x01);
    /* Unmask IRQ0 (PIT) and IRQ1 (PS/2 keyboard); mask everything else. */
    outb(0x21, 0xFC);
    outb(0xA1, 0xFF);
}

static void pit_init_100hz(void)
{
    const uint16_t divisor = (uint16_t)(1193180u / 100u);
    outb(0x43, 0x36);
    outb(0x40, (uint8_t)(divisor & 0xFFu));
    outb(0x40, (uint8_t)((divisor >> 8) & 0xFFu));
}

static void send_eoi(uint8_t vector)
{
    if (apic_enabled())
    {
        lapic_eoi();
        return;
    }
    if (vector >= 40)
        outb(0xA0, 0x20);
    outb(0x20, 0x20);
}

static void handle_nm(void)
{
    sched_task_t *cur = sched_get_current();

    fpu_clear_ts();
    if (!cur)
        return;

    if (cur->fpu.valid)
    {
        fpu_restore(fpu_state_data(&cur->fpu));
    }
    else
    {
        fpu_restore(fpu_clean_image);
        cur->fpu.valid = 1;
    }
}

static void kill_user_fault(struct regs *r, const char *name, uint64_t cr2)
{
    sched_task_t *cur = sched_get_current();

    console_puts("[FAULT] user pid=");
    console_putdec(cur && cur->proc ? cur->proc->pid : 0);
    console_puts(" ");
    console_puts(name);
    console_puts(" vec=");
    console_putdec((uint32_t)r->int_no);
    console_puts(" err=0x");
    console_put_hex(r->err_code);
    console_puts(" rip=0x");
    console_put_hex(r->rip);
    if (r->int_no == 14)
    {
        console_puts(" cr2=0x");
        console_put_hex(cr2);
    }
    console_putc('\n');

    __asm__ volatile("sti");
    sched_exit_group(128 + 11);
}

void idt_dispatch(struct regs *r)
{
    const uint8_t vec = (uint8_t)r->int_no;
    const int from_user = (r->cs & 3u) != 0;

    if (vec == 7) /* #NM: lazy FPU/SSE switch */
    {
        handle_nm();
        return;
    }

    if (vec == 14) /* #PF */
    {
        uint64_t cr2 = 0;
        __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));

        if (!from_user)
        {
            uintptr_t fixup = ex_table_lookup((uintptr_t)r->rip);
            if (fixup)
            {
                r->rip = (uint64_t)fixup;
                return;
            }
            console_puts("[PANIC] kernel #PF cr2=0x");
            console_put_hex(cr2);
            console_puts(" err=0x");
            console_put_hex(r->err_code);
            console_puts(" rip=0x");
            console_put_hex(r->rip);
            console_putc('\n');
            panic("kernel page fault");
        }

        kill_user_fault(r, "#PF", cr2);
        return;
    }

    if (vec < 32)
    {
        if (from_user)
        {
            kill_user_fault(r, "exception", 0);
            return;
        }
        console_puts("[PANIC] kernel exception vec=");
        console_putdec(vec);
        console_puts(" err=0x");
        console_put_hex(r->err_code);
        console_puts(" rip=0x");
        console_put_hex(r->rip);
        console_putc('\n');
        panic("unhandled kernel CPU exception");
    }

    if (vec == LAPIC_SPURIOUS_VECTOR)
        return;

    if (vec == LAPIC_TLB_IPI_VECTOR)
    {
        paging_tlb_ipi_handler();
        lapic_eoi();
        return;
    }

    if (vec == 128)
    {
        amd64_syscall_entry(r);
        return;
    }

    if (vec == 32 || vec == LAPIC_TIMER_VECTOR)
    {
        send_eoi(vec);
        sched_tick(from_user);
        return;
    }

    if (vec == 33)
    {
        kbd_handle_irq();
        send_eoi(vec);
        return;
    }

    if (vec >= LAPIC_MSI_VECTOR_BASE &&
        vec < LAPIC_MSI_VECTOR_BASE + LAPIC_MSI_VECTOR_COUNT)
    {
        const uint32_t msi_irq = LAPIC_MSI_IRQ_BASE +
                                 (uint32_t)(vec - LAPIC_MSI_VECTOR_BASE);
        if (handlers[vec])
            handlers[vec](r);
        else
            device_irq_dispatch(msi_irq);
        lapic_eoi();
        return;
    }

    if (handlers[vec])
        handlers[vec](r);
    else if (vec >= 34 && vec < 48)
        device_irq_dispatch((uint32_t)(vec - 32u));

    if (vec >= 32 && vec < 48)
        send_eoi(vec);
}

void arch_device_irq_enable(uint32_t irq)
{
    /* Never alter timer (IRQ0), keyboard (IRQ1) or 8259 cascade (IRQ2). */
    if (irq < 3 || irq >= 16)
        return;

    if (apic_enabled())
    {
        ioapic_route_irq((uint8_t)irq, false);
        return;
    }

    if (irq < 8)
    {
        uint8_t mask = inb(0x21);
        outb(0x21, (uint8_t)(mask & ~(1u << irq)));
    }
    else
    {
        uint8_t m = inb(0x21);
        outb(0x21, (uint8_t)(m & ~(1u << 2)));
        uint8_t s = inb(0xA1);
        outb(0xA1, (uint8_t)(s & ~(1u << (irq - 8))));
    }
}

void arch_device_irq_disable(uint32_t irq)
{
    if (irq < 3 || irq >= 16)
        return;

    if (apic_enabled())
    {
        ioapic_route_irq((uint8_t)irq, true);
        return;
    }

    if (irq < 8)
    {
        uint8_t mask = inb(0x21);
        outb(0x21, (uint8_t)(mask | (1u << irq)));
    }
    else
    {
        uint8_t s = inb(0xA1);
        outb(0xA1, (uint8_t)(s | (1u << (irq - 8))));
    }
}

static uint32_t msi_next_slot;

int arch_pci_alloc_msi(uint32_t *out_irq, uint64_t *out_addr,
                       uint32_t *out_data)
{
    if (!out_irq || !out_addr || !out_data)
        return -1;
    if (!apic_enabled())
        return -1;

    const uint32_t apic_id = lapic_id();
    if (apic_id > 0xFFu)
        return -1;

    const uint32_t slot =
        __atomic_fetch_add(&msi_next_slot, 1u, __ATOMIC_ACQ_REL);
    if (slot >= LAPIC_MSI_VECTOR_COUNT)
    {
        __atomic_sub_fetch(&msi_next_slot, 1u, __ATOMIC_RELAXED);
        return -1;
    }

    const uint8_t vec = (uint8_t)(LAPIC_MSI_VECTOR_BASE + slot);
    if (pci_msi_format_x86(apic_id, vec, out_addr, out_data) != 0)
        return -1;

    *out_irq = LAPIC_MSI_IRQ_BASE + slot;
    return 0;
}

void idt_register_handler(uint8_t vector, isr_t handler)
{
    handlers[vector] = handler;
}

void idt_load_ap(void)
{
    __asm__ volatile("lidt (%0)" : : "r"(&idtp) : "memory");
}

void idt_init(void)
{
    memset(idt, 0, sizeof(idt));
    memset(handlers, 0, sizeof(handlers));

    void (*const stubs[32])(void) = {
        isr0,  isr1,  isr2,  isr3,  isr4,  isr5,  isr6,  isr7,
        isr8,  isr9,  isr10, isr11, isr12, isr13, isr14, isr15,
        isr16, isr17, isr18, isr19, isr20, isr21, isr22, isr23,
        isr24, isr25, isr26, isr27, isr28, isr29, isr30, isr31,
    };

    /* Match the per-CPU TSS in gdt_init_cpu(). These vectors can arrive
     * with a kernel CS, user GS and an untrusted or unusable RSP. */
    static const uint8_t ist[32] = { [8] = 1, [2] = 2, [18] = 3 };
    for (uint8_t i = 0; i < 32; i++)
        idt_set_gate(i, stubs[i], ist[i], 0x8Eu);

    void (*const irqs[16])(void) = {
        isr32, isr33, isr34, isr35, isr36, isr37, isr38, isr39,
        isr40, isr41, isr42, isr43, isr44, isr45, isr46, isr47,
    };
    for (uint8_t i = 0; i < 16; i++)
        idt_set_gate((uint8_t)(32 + i), irqs[i], 0, 0x8Eu);

    idt_set_gate(LAPIC_TIMER_VECTOR, isr48, 0, 0x8Eu);

    void (*const msis[LAPIC_MSI_VECTOR_COUNT])(void) = {
        isr64, isr65, isr66, isr67, isr68, isr69, isr70, isr71,
        isr72, isr73, isr74, isr75, isr76, isr77, isr78, isr79,
        isr80, isr81, isr82, isr83, isr84, isr85, isr86, isr87,
        isr88, isr89, isr90, isr91, isr92, isr93, isr94, isr95,
    };
    for (uint8_t i = 0; i < LAPIC_MSI_VECTOR_COUNT; i++)
        idt_set_gate((uint8_t)(LAPIC_MSI_VECTOR_BASE + i), msis[i], 0, 0x8Eu);

    idt_set_gate(128, isr128, 0, 0xEEu); /* Ring-3 int 0x80 fallback */
    idt_set_gate(LAPIC_TLB_IPI_VECTOR, isr254, 0, 0x8Eu);
    idt_set_gate(LAPIC_SPURIOUS_VECTOR, isr255, 0, 0x8Eu);

    idtp.limit = (uint16_t)(sizeof(idt) - 1);
    idtp.base = (uint64_t)(uintptr_t)idt;

    pic_remap();
    pit_init_100hz();

    __asm__ volatile("lidt (%0)" : : "r"(&idtp) : "memory");
}
