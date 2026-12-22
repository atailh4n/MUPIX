// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/arch_init.h>
#include <arch/acpi.h>
#include <arch/apic.h>
#include <arch/ata.h>
#include <arch/console.h>
#include <arch/fb.h>
#include <arch/fpu.h>
#include <arch/gdt.h>
#include <arch/idt.h>
#include <arch/io.h>
#include <arch/ioapic.h>
#include <arch/keyboard.h>
#include <arch/lapic.h>
#include <arch/memlayout.h>
#include <arch/mmio.h>
#include <arch/multiboot2.h>
#include <arch/paging.h>
#include <arch/pci.h>
#include <arch/percpu.h>
#include <arch/serial.h>
#include <arch/smp.h>
#include <arch/task.h>
#include <arch/user.h>
#include <arch/vga.h>
#include <arch/virtio_gpu.h>
#include <kernel/boot.h>
#include <kernel/console.h>
#include <kernel/kmalloc.h>
#include <kernel/panic.h>
#include <kernel/pmm.h>
#include <kernel/random.h>
#include <kernel/sched.h>
#include <kernel/stack_chk.h>
#include <string.h>

static mb2_parsed_t boot_mb2;
bool arch_smap_enabled;

static bool cpu_has_nx(void)
{
    uint32_t eax = 0x80000001u, ebx = 0, ecx = 0, edx = 0;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    return (edx & (1u << 20)) != 0;
}

static uint32_t cpuid_leaf7_ebx(void)
{
    uint32_t max_leaf = 0, ebx = 0, ecx = 0, edx = 0;
    __asm__ volatile("cpuid" : "+a"(max_leaf), "=b"(ebx), "=c"(ecx), "=d"(edx));
    if (max_leaf < 7)
        return 0;
    uint32_t eax = 7;
    ecx = 0;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    return ebx;
}

static bool cpu_has_smep(void)
{
    return (cpuid_leaf7_ebx() & (1u << 7)) != 0;
}

static bool cpu_has_smap(void)
{
    return (cpuid_leaf7_ebx() & (1u << 20)) != 0;
}

__attribute__((no_stack_protector))
void arch_init(uint64_t magic, uint64_t mb2_info_phys)
{
    /* Seed stack-protector canary before any protected C function runs. */
    uint32_t tsc_lo, tsc_hi;
    __asm__ volatile("rdtsc" : "=a"(tsc_lo), "=d"(tsc_hi) : : "memory");
    __stack_chk_guard = stack_chk_mix(((uint64_t)tsc_hi << 32) | tsc_lo);

    /* Probe serial early so panics have a channel when COM1 is present. */
    serial_init();

    if (magic != MULTIBOOT2_BOOTLOADER_MAGIC)
        panic("arch_init: Wrong MULTIBOOT2 magic");

    paging_enable_nx(cpu_has_nx());

    percpu_init();
    gdt_init();
    idt_init();
    arch_syscall_init();
    arch_fpu_init();

    boot_memmap_t memmap;
    boot_mem_region_t regions[PMM_MAX_REGIONS];
    pmm_reserved_region_t reserved[PMM_MAX_RESERVED];

    if (!mb2_parse(mb2_info_phys, &boot_mb2, regions, PMM_MAX_REGIONS,
                   reserved, PMM_MAX_RESERVED, &memmap))
        panic("arch_init: Failed to parse Multiboot2 memory map");

    pmm_init(&memmap);
    paging_init(&memmap);
    mmio_init();

    /*
     * Scale the kernel heap with available RAM on 64-bit hosts so 16 KiB
     * stacks, FAT32 caches and 4 MiB execve buffers have comfortable headroom.
     */
    size_t heap_size = KMALLOC_DEFAULT_SIZE;
    const uint64_t free_bytes = (uint64_t)pmm_free_frames() * PMM_FRAME_SIZE;
    if (free_bytes >= 256ULL * 1024 * 1024)
        heap_size = 16u * 1024u * 1024u;
    else if (free_bytes >= 64ULL * 1024 * 1024)
        heap_size = 8u * 1024u * 1024u;
    kmalloc_init(heap_size);

    /*
     * Bring up UEFI GOP / VBE framebuffer and console EARLY so real 64-bit
     * PCs display every boot diagnostic line on screen immediately.
     */
    vga_enable(boot_mb2.is_ega_text || !boot_mb2.has_fb);
    if (boot_mb2.has_fb)
        arch_fb_init(&boot_mb2);
    console_init();

    console_puts("[OK] amd64 long mode, 4-level paging, W^X");
    if (paging_nx_enabled() || cpu_has_smep() || arch_smap_enabled)
    {
        int first = 1;
        console_puts(" (");
        if (paging_nx_enabled())
        {
            console_puts("NX");
            first = 0;
        }
        if (cpu_has_smep())
        {
            console_puts(first ? "SMEP" : ", SMEP");
            first = 0;
        }
        if (arch_smap_enabled)
            console_puts(first ? "SMAP" : ", SMAP");
        console_puts(")");
    }
    console_putc('\n');

    acpi_init(&boot_mb2);
    apic_init();

    if (apic_enabled())
        lapic_timer_calibrate();

    sched_init();

    if (apic_enabled())
    {
        lapic_timer_start();
        ioapic_route_irq(0, true); /* PIT masked: LAPIC timer owns ticks */
    }

    __asm__ volatile("sti");

    smp_init();
    kbd_init();
    ata_init();

    pci_init();

    /* If no Multiboot2 framebuffer existed, try virtio-gpu now that PCI is up. */
    if (!fb_active())
    {
        if (arch_fb_init(&boot_mb2))
            console_init();
    }

    random_init();

    boot_info_t info = {
        .memmap = NULL,
        .initrd = NULL,
        .initrd_size = 0,
        .cmdline = boot_mb2.has_cmdline ? boot_mb2.cmdline : NULL,
        .cmdline_len = boot_mb2.has_cmdline ? boot_mb2.cmdline_len : 0,
        .timer_running = true,
    };

    if (boot_mb2.has_initrd)
    {
        if (boot_mb2.initrd_end > DIRECT_MAP_LIMIT)
            panic("arch_init: initrd above direct-map limit");
        info.initrd = phys_to_virt(boot_mb2.initrd_start);
        info.initrd_size = (size_t)(boot_mb2.initrd_end - boot_mb2.initrd_start);
    }

    kernel_main(&info);
}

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
        uint64_t r = 0;
        uint8_t ok = 0;
        __asm__ volatile("rdrand %0; setc %1"
                         : "=r"(r), "=qm"(ok)
                         :
                         : "cc");
        if (ok)
            sample ^= r;
    }

    return sample;
}

void arch_fpu_init(void)
{
    uint64_t cr0 = fpu_read_cr0();
    cr0 &= ~(CR0_EM | CR0_TS);
    cr0 |= CR0_MP | CR0_NE | CR0_WP;
    fpu_write_cr0(cr0);

    uint64_t cr4 = fpu_read_cr4() | CR4_OSFXSR | CR4_OSXMMEXCPT;
    if (cpu_has_smep())
        cr4 |= CR4_SMEP;
    if (cpu_has_smap())
    {
        cr4 |= CR4_SMAP;
        arch_smap_enabled = true;
    }
    fpu_write_cr4(cr4);
    if (arch_smap_enabled)
        __asm__ volatile(".byte 0x0f, 0x01, 0xca" ::: "memory", "cc"); /* clac */

    fpu_init_live();
}
