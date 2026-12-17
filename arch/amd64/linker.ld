/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
OUTPUT_FORMAT(elf64-x86-64)
ENTRY(_start)

/*
 * amd64 higher-half linker script.
 *
 * Physical load starts at 1 MiB (0x00100000).  The Multiboot2 header and
 * 32-bit -> 64-bit bootstrap stub live first in .boot (identity-mapped at
 * 0x00100000 so GRUB2 jumps straight into _start in 32-bit protected mode
 * and finds the Multiboot2 header well within the first 32 KiB of the ELF).
 *
 * The kernel proper is linked in the top 2 GiB (-mcmodel=kernel) starting at
 * 0xFFFFFFFF80000000 + physical offset, with separate load headers so the
 * boot stub and higher-half kernel have clean physical addresses (p_paddr).
 */

KERNEL_VIRT_BASE = 0xFFFFFFFF80000000;
KERNEL_PHYS_BASE = 0x00100000;

PHDRS
{
    boot   PT_LOAD FLAGS(7); /* R | W | X: 32-bit bootstrap + boot page tables */
    text   PT_LOAD FLAGS(5); /* R | X */
    rodata PT_LOAD FLAGS(4); /* R */
    data   PT_LOAD FLAGS(6); /* R | W */
}

SECTIONS
{
    . = KERNEL_PHYS_BASE;
    __boot_phys_start = .;

    .boot : ALIGN(4K)
    {
        KEEP(*(.multiboot2))
        *(.boot.text*)
        *(.boot.rodata*)
        *(.boot.data*)
        . = ALIGN(4K);
        *(.boot.bss*)
    } :boot

    . = ALIGN(4K);
    __boot_phys_end = .;

    /* Advance into the higher half while keeping contiguous physical load. */
    . += KERNEL_VIRT_BASE;
    __kernel_start = KERNEL_VIRT_BASE + KERNEL_PHYS_BASE;
    __kernel_text_start = .;

    .text : AT(ADDR(.text) - KERNEL_VIRT_BASE) ALIGN(4K)
    {
        *(.text*)
    } :text

    . = ALIGN(4K);
    __kernel_text_end = .;

    .rodata : AT(ADDR(.rodata) - KERNEL_VIRT_BASE) ALIGN(4K)
    {
        *(.rodata*)
        . = ALIGN(8);
        __ex_table_start = .;
        KEEP(*(.ex_table))
        __ex_table_end = .;
    } :rodata

    . = ALIGN(4K);
    __kernel_rodata_end = .;

    .data : AT(ADDR(.data) - KERNEL_VIRT_BASE) ALIGN(4K)
    {
        *(.data*)
    } :data

    .bss : AT(ADDR(.bss) - KERNEL_VIRT_BASE) ALIGN(4K)
    {
        *(COMMON)
        *(.bss*)
    } :data

    . = ALIGN(4K);
    __kernel_end = .;

    /DISCARD/ :
    {
        *(.comment)
        *(.note*)
        *(.eh_frame*)
    }
}
