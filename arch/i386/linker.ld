/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
OUTPUT_FORMAT(elf32-i386)

/*
 * Higher-half kernel layout:
 *   virtual base : 0xC0000000 (direct map)
 *   link address : 0xC0100000 (virtual start of the image)
 *   load address : 0x00100000 (physical start of the image)
 *
 * Every section's load address is its virtual address minus the virtual
 * base, so the ELF program headers carry p_paddr = 0x100000.. while the
 * kernel executes at 0xC0100000...
 *
 * The ELF entry point is the virtual address of `_start`, as the ELF
 * specification requires.  Multiboot loaders translate it to the
 * physical address through the program headers (GRUB: entry - p_vaddr
 * + p_paddr; QEMU: the same when p_vaddr != p_paddr), so they jump to
 * the bootstrap code in boot.asm with paging off.
 */

KERNEL_VIRT_BASE = 0xC0000000;
KERNEL_PHYS_BASE = 0x100000;

ENTRY(_start)

SECTIONS
{
    . = KERNEL_VIRT_BASE + KERNEL_PHYS_BASE;

    __kernel_start      = .;
    __kernel_virt_start = .;
    __kernel_phys_start = KERNEL_PHYS_BASE;

    .text : AT(ADDR(.text) - KERNEL_VIRT_BASE) ALIGN(4K)
    {
        KEEP(*(.multiboot))
        *(.text*)
    }

    .rodata : AT(ADDR(.rodata) - KERNEL_VIRT_BASE) ALIGN(4K)
    {
        *(.rodata*)
        . = ALIGN(4);
        __ex_table_start = .;
        KEEP(*(.ex_table))
        __ex_table_end = .;
    }

    .data : AT(ADDR(.data) - KERNEL_VIRT_BASE) ALIGN(4K)
    {
        *(.data*)
    }

    .bss : AT(ADDR(.bss) - KERNEL_VIRT_BASE) ALIGN(4K)
    {
        *(COMMON)
        *(.bss*)
        . = ALIGN(4K);
    }

    __kernel_end      = .;
    __kernel_phys_end = . - KERNEL_VIRT_BASE;
}
