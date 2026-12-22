// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/smp.h>
#include <arch/acpi.h>
#include <arch/apic.h>
#include <arch/arch_init.h>
#include <arch/fpu.h>
#include <arch/gdt.h>
#include <arch/idt.h>
#include <arch/lapic.h>
#include <arch/memlayout.h>
#include <arch/paging.h>
#include <arch/percpu.h>
#include <arch/user.h>
#include <kernel/acpi_madt.h>
#include <kernel/console.h>
#include <kernel/pmm.h>
#include <kernel/sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define AP_TRAMPOLINE_VECTOR (AP_TRAMPOLINE_ADDR >> 12)
#define AP_INIT_DELAY_MS     10u
#define AP_SIPI_GAP_US       200u
#define AP_ONLINE_TIMEOUT_US 100000u
#define PM_TIMER_HZ          3579545u

/* Mailbox physical addresses matching arch/amd64/boot/ap_trampoline.S. */
#define MAILBOX_CR3   0x8F00ULL
#define MAILBOX_STACK 0x8F08ULL
#define MAILBOX_ENTRY 0x8F10ULL
#define MAILBOX_CPU   0x8F18ULL
#define MAILBOX_EFER  0x8F20ULL

extern uint8_t ap_trampoline_start[];
extern uint8_t ap_trampoline_end[];

static uint64_t bsp_cr0;
static uint64_t bsp_cr4;

static void delay_us(uint32_t us)
{
    const struct acpi_info *info = acpi_get_info();
    if (info->pm_timer_supported)
    {
        const uint32_t mask = info->pm_timer_32bit ? 0xFFFFFFFFu : 0xFFFFFFu;
        const uint32_t ticks = (us * (PM_TIMER_HZ / 1000u) + 999u) / 1000u;
        const uint32_t start = acpi_pm_timer_read();
        for (uint32_t guard = 0; guard < 100000000u; guard++)
        {
            if (((acpi_pm_timer_read() - start) & mask) >= ticks)
                return;
        }
        return;
    }
    for (volatile uint32_t i = 0; i < us * 20u; i++)
        ;
}

static void delay_ms(uint32_t ms)
{
    while (ms--)
        delay_us(1000);
}

static void smp_ap_entry(struct cpu *c)
{
    if (!c)
    {
        for (;;)
            __asm__ volatile("cli; hlt");
    }

    percpu_load_cpu(c);
    paging_switch(paging_kernel_dir_phys());
    gdt_init_cpu(c);
    idt_load_ap();
    arch_syscall_init();

    fpu_write_cr0(bsp_cr0);
    fpu_write_cr4(bsp_cr4);
    if (arch_smap_enabled)
        __asm__ volatile(".byte 0x0f, 0x01, 0xca" ::: "memory", "cc"); /* clac */
    fpu_init_live();

    if (lapic_init_ap() != 0)
    {
        for (;;)
            __asm__ volatile("cli; hlt");
    }

    lapic_timer_start_ap();
    __atomic_store_n(&c->online, 1, __ATOMIC_RELEASE);

    sched_ap_start();
    for (;;)
        __asm__ volatile("cli; hlt");
}

static int bring_up_ap(struct cpu *c)
{
    *(volatile uint64_t *)phys_to_virt(MAILBOX_CR3) =
        (uint64_t)paging_boot_dir_phys();
    *(volatile uint64_t *)phys_to_virt(MAILBOX_STACK) = c->kernel_stack_top;
    *(volatile uint64_t *)phys_to_virt(MAILBOX_ENTRY) =
        (uint64_t)(uintptr_t)smp_ap_entry;
    *(volatile uint64_t *)phys_to_virt(MAILBOX_CPU) =
        (uint64_t)(uintptr_t)c;
    *(volatile uint32_t *)phys_to_virt(MAILBOX_EFER) =
        paging_nx_enabled() ? (1u << 11) : 0u;

    __asm__ volatile("mfence" ::: "memory");

    if (lapic_send_init(c->apic_id) != 0)
        return -1;
    delay_ms(AP_INIT_DELAY_MS);

    if (lapic_send_sipi(c->apic_id, AP_TRAMPOLINE_VECTOR) != 0)
        return -1;
    delay_us(AP_SIPI_GAP_US);

    if (lapic_send_sipi(c->apic_id, AP_TRAMPOLINE_VECTOR) != 0)
        return -1;
    delay_us(AP_SIPI_GAP_US);

    for (uint32_t waited = 0; waited < AP_ONLINE_TIMEOUT_US; waited += 100)
    {
        if (__atomic_load_n(&c->online, __ATOMIC_ACQUIRE) != 0)
            return 0;
        delay_us(100);
    }
    return -1;
}

void smp_init(void)
{
    if (!apic_enabled())
    {
        console_puts("[--] smp: APIC not enabled, staying uniprocessor\n");
        return;
    }

    cpus[0].apic_id = lapic_id();
    cpus[0].online = 1;

    const struct madt_info *madt = apic_madt_info();
    uint32_t discovered = (madt != NULL) ? madt->cpu_stored : 1;
    if (discovered == 0)
        discovered = 1;

    uint32_t online = 1;
    if (discovered > 1)
    {
        const size_t tramp_sz =
            (size_t)(ap_trampoline_end - ap_trampoline_start);
        if (tramp_sz < 0xF00u)
        {
            memcpy(phys_to_virt(AP_TRAMPOLINE_ADDR), ap_trampoline_start,
                   tramp_sz);

            bsp_cr0 = fpu_read_cr0();
            bsp_cr4 = fpu_read_cr4();

            uint32_t next = 1;
            for (uint32_t i = 0; i < discovered && i < madt->cpu_stored; i++)
            {
                const uint32_t id = madt->cpu_apic_ids[i];
                if (id == cpus[0].apic_id)
                    continue;
                if (next >= MAX_CPUS)
                    break;

                struct cpu *c = &cpus[next];
                c->index = next;
                c->apic_id = id;
                c->online = 0;

                phys_addr_t stack = 0;
                if (!pmm_alloc_contiguous(4, &stack))
                    break;
                c->kernel_stack_top =
                    ((uint64_t)(uintptr_t)phys_to_virt(stack) +
                     4u * PMM_FRAME_SIZE) &
                    ~0xFULL;

                sched_cpu_prepare(c);

                if (bring_up_ap(c) == 0)
                {
                    online++;
                    next++;
                }
                else
                {
                    console_puts("[--] smp: AP ");
                    console_putdec(id);
                    console_puts(" did not come online\n");
                }
            }
            percpu_set_count(next);
        }
    }

    console_puts("[OK] smp: ");
    console_putdec(online);
    console_puts(online == 1 ? " CPU online (BSP id " : " CPUs online (BSP id ");
    console_putdec(cpus[0].apic_id);
    console_puts(")\n");
}
