/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
OUTPUT_FORMAT(elf64-x86-64)
ENTRY(_start)

/*
 * amd64 ELF64 userland linker script.
 *
 * Separate page-aligned RX / R / RW PT_LOAD segments enforce W^X in hardware
 * via the x86_64 NX bit.  FILEHDR + PHDRS live in the first segment so
 * AT_PHDR is readable at run time.
 */
PHDRS
{
    text   PT_LOAD FILEHDR PHDRS FLAGS(5);
    rodata PT_LOAD FLAGS(4);
    data   PT_LOAD FLAGS(6);
    tls    PT_TLS FLAGS(4);
}

SECTIONS
{
    . = 0x400000 + SIZEOF_HEADERS;

    .text : ALIGN(4K)
    {
        *(.text*)
        *(.init)
        *(.fini)
    } :text

    .rodata : ALIGN(4K)
    {
        *(.rodata*)
    } :rodata

    .data : ALIGN(4K)
    {
        *(.data*)
        PROVIDE_HIDDEN(__preinit_array_start = .);
        KEEP(*(.preinit_array*))
        PROVIDE_HIDDEN(__preinit_array_end = .);
        PROVIDE_HIDDEN(__init_array_start = .);
        KEEP(*(.init_array*))
        PROVIDE_HIDDEN(__init_array_end = .);
        PROVIDE_HIDDEN(__fini_array_start = .);
        KEEP(*(.fini_array*))
        PROVIDE_HIDDEN(__fini_array_end = .);
    } :data

    .bss : ALIGN(4K)
    {
        *(COMMON)
        *(.bss*)
    } :data

    .tdata : ALIGN(8)
    {
        *(.tdata*)
    } :data :tls

    .tbss : ALIGN(8)
    {
        *(.tbss*)
    } :data :tls

    /DISCARD/ :
    {
        *(.comment)
        *(.note*)
        *(.eh_frame*)
    }
}
