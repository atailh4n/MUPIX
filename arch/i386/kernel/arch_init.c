// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include "arch/arch_init.h"
#include <arch/idt.h>
#include <arch/fpu.h>
#include <arch/task.h>
#include <arch/fb.h>
#include <arch/gdt.h>
#include <arch/vga.h>
#include <arch/memlayout.h>
#include <arch/multiboot.h>
#include <arch/paging.h>
#include <arch/ata.h>
#include <arch/acpi.h>
#include <arch/apic.h>
#include <arch/ioapic.h>
#include <arch/lapic.h>
#include <arch/percpu.h>
#include <arch/smp.h>
#include <arch/mmio.h>
#include <arch/pci.h>
#include <arch/virtio_net.h>
#include <kernel/boot.h>
#include <kernel/panic.h>
#include <kernel/pmm.h>
#include <kernel/kmalloc.h>
#include <kernel/vm.h>
#include <kernel/sched.h>
#include <kernel/console.h>
#include <kernel/block.h>
#include <kernel/net.h>
#include <kernel/random.h>
#include <kernel/stack_chk.h>
#include <string.h>

/**
 * i386 Architecture Initialization
 *
 * This module orchestrates the boot process for the i386 architecture.
 * It sets up memory management, hardware tables (GDT/IDT), and starts
 * the scheduler before handing off to the generic kernel main.
 *
 * The kernel runs in the higher half; the Multiboot pointer the
 * bootloader hands over is physical and is translated once, here.
 */

/*
 * The first C entry on i386.  It is compiled without the stack
 * protector because it installs the canary itself: the guard must be
 * live before any protected function runs.
 */
__attribute__((no_stack_protector))
void arch_init(unsigned int magic, uint32_t mb_info_phys)
{
    /*
     * FIRST statement: seed the stack-protector canary before any call.
     * rdtsc is available from reset; both halves are mixed so the guard
     * is non-zero and unpredictable at boot.
     */
    uint32_t tsc_lo, tsc_hi;

    __asm__ volatile("rdtsc" : "=a"(tsc_lo), "=d"(tsc_hi) : : "memory");
    __stack_chk_guard = stack_chk_mix(((uint64_t)tsc_hi << 32) | tsc_lo);

    if (magic != MULTIBOOT_MAGIC)
    {
        panic("arch_init: Wrong MULTIBOOT_MAGIC");
    }

    multiboot_info_t *mb_info = (multiboot_info_t *)phys_to_virt(mb_info_phys);

    /* Per-CPU descriptors must exist before the BSP GDT is built. */
    percpu_init();

    gdt_init();
    idt_init();

    /*
     * Floating point: the kernel itself is built -mno-sse/-mno-mmx and
     * never executes an FP instruction; the FPU belongs to userland.
     * Enable SSE/SSE exceptions for ring 3, make sure x87 is not
     * emulated, and start from clean architectural state.  CR0.TS is
     * armed on every context switch (kernel/mm/sched.c).
     */
    arch_fpu_init();

    asm volatile("sti");

    bool memmap_built = false;
    boot_memmap_t memmap;
    boot_mem_region_t regions[PMM_MAX_REGIONS];
    pmm_reserved_region_t reserved[PMM_MAX_RESERVED];

    memmap_built = multiboot_build_memmap(mb_info, regions, PMM_MAX_REGIONS,
                                          reserved, PMM_MAX_RESERVED, &memmap);

    if (!memmap_built)
        panic("arch_init: Failed to build memory map");

    /*
     * Reserve the AP trampoline page (0x8000) before pmm_init() carves
     * its early frame pool: the PMM allocates from the lowest frames
     * first, so a later pmm_mark_used() could not undo an allocation
     * that already handed this page out.
     */
    if (memmap.reserved_count >= PMM_MAX_RESERVED)
        panic("arch_init: no room to reserve the AP trampoline page");

    reserved[memmap.reserved_count].start = AP_TRAMPOLINE_ADDR;
    reserved[memmap.reserved_count].end = AP_TRAMPOLINE_ADDR + PMM_FRAME_SIZE;
    memmap.reserved_count++;

    pmm_init(&memmap);

    paging_init(&memmap, mb_info);

    /*
     * Reserve the device MMIO window's page tables before any address
     * space is created: user directories share PDE 768..1023.
     */
    mmio_init();

    vm_init();

    /*
     * The heap is needed by ACPI/APIC bring-up on some paths and by the
     * scheduler, and smp_init() creates each AP's idle task, so the
     * scheduler must be ready before the APs are started.
     */
    kmalloc_init(KMALLOC_DEFAULT_SIZE);

    acpi_init();

    apic_init();

    /*
     * Calibrate once on the BSP against the ACPI PM timer (PIT fallback),
     * then start the periodic tick and silence the IOAPIC's PIT line so
     * there is exactly one tick source per CPU.
     */
    if (apic_enabled())
        lapic_timer_calibrate();

    sched_init();

    if (apic_enabled())
    {
        lapic_timer_start();
        ioapic_route_irq(0, true); /* PIT IRQ0 masked: LAPIC timer owns ticks */
    }

    smp_init();

    ata_init();

    /*
     * PCI enumeration (mechanism #1) and the virtio-net PCI probe.  Both
     * run after mmio_init(): the device MMIO window's page tables must
     * exist before virtio_pci_probe() maps the BARs into it.  The network
     * device itself is brought up after console_init(), when its status
     * line can be printed and the PMM is long since ready.
     */
    pci_init();
    virtio_net_probe();

    /*
     * Linear framebuffer, if the bootloader set a graphics mode.  Must
     * run after mmio_init() (the device window's page tables exist) and
     * before console_init(), which picks the framebuffer text console
     * when there is one.  Without a framebuffer this prints one line and
     * the boot stays on VGA text.
     */
    arch_fb_init(mb_info);

    /*
     * Boot policy is generic now (kernel/main.c): this file only fills in
     * what the architecture discovered and hands over.  The console is
     * brought up here, right before the hand-off, so the i386 VGA clear
     * still happens at exactly the same point in the boot log.
     */
    console_init();

    /*
     * Network: virtio-net over virtio-pci, configured with QEMU's
     * user-mode network defaults (there is no DHCP client and no device
     * tree to carry the addresses): guest 10.0.2.15/24, gateway
     * 10.0.2.2, DNS 10.0.2.3.  The scheduler tick is the stack's time
     * source for ARP/TCP timeouts.  Without a device this prints the
     * clean "[--] net: no network device" fallback.
     */
    net_set_tick_source(sched_get_ticks);
    dns_set_server(NET_IP4(10, 0, 2, 3));
    virtio_net_init(NET_IP4(10, 0, 2, 15), NET_IP4(255, 255, 255, 0),
                    NET_IP4(10, 0, 2, 2));

    /*
     * Seed the CSPRNG once the clock (TSC), scheduler and PMM exist.  The
     * entropy hook below reads rdtsc, which is available from reset.
     */
    random_init();

    boot_info_t info = {
        .memmap = NULL, /* pmm_init() already consumed it above */
        .disk = block_first(),
        .initrd = NULL,
        .initrd_size = 0,
        .timer_running = true, /* PIT tick (and LAPIC when APIC is on) */
    };

    if ((mb_info->flags & (1 << 3)) && mb_info->mods_count > 0)
    {
        multiboot_module_t *mod =
            (multiboot_module_t *)phys_to_virt(mb_info->mods_addr);

        /* The whole initrd must be inside the direct-map window. */
        if (mod->mod_start >= DIRECT_MAP_LIMIT || mod->mod_end > DIRECT_MAP_LIMIT)
            panic("arch_init: initrd above the direct-map window");

        info.initrd = phys_to_virt(mod->mod_start);
        info.initrd_size = mod->mod_end - mod->mod_start;
    }

    kernel_main(&info);
}

/*
 * Entropy hook for the kernel CSPRNG (kernel/random/random.c): the x86
 * timestamp counter is cheap and jittery, which is exactly what the
 * boot-time sampling loop wants.  It is not a hardware TRNG.
 */
uint64_t arch_entropy_sample(void)
{
    static int rdrand_checked;
    static int has_rdrand;
    uint32_t lo, hi;

    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi) : : "memory");
    uint64_t sample = ((uint64_t)hi << 32) | lo;

    if (!rdrand_checked)
    {
        uint32_t eax = 1, ebx = 0, ecx = 0, edx = 0;
        __asm__ volatile("cpuid"
                         : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
        has_rdrand = (ecx & (1u << 30)) != 0;
        rdrand_checked = 1;
    }

    if (has_rdrand)
    {
        uint32_t r = 0;
        uint8_t ok = 0;
        __asm__ volatile("rdrand %0; setc %1"
                         : "=r"(r), "=qm"(ok)
                         :
                         : "cc");
        if (ok)
            sample ^= ((uint64_t)r << 17) ^ r;
    }

    return sample;
}

/*
 * arch_fpu_init - One-time FPU/SSE bring-up on the BSP
 *
 * - CR0: clear EM (native x87, no emulation) and TS (start usable);
 *   set MP (WAIT/FWAIT honours TS) and NE (native exception reporting).
 * - CR4: OSFXSR makes FXSAVE/FXRSTOR cover XMM and enables SSE in ring
 *   3; OSXMMEXCPT routes unmasked SSE faults to #XF.  The kernel never
 *   uses SSE itself.
 * - Reset the live x87/SSE state to the architectural defaults.
 *
 * APs inherit the BSP's CR0/CR4 through smp.c's saved copies.
 */
void arch_fpu_init(void)
{
    uint32_t cr0 = fpu_read_cr0();

    cr0 &= ~(CR0_EM | CR0_TS);
    cr0 |= CR0_MP | CR0_NE | CR0_WP;
    fpu_write_cr0(cr0);

    fpu_write_cr4(fpu_read_cr4() | CR4_OSFXSR | CR4_OSXMMEXCPT);

    fpu_init_live();
}
