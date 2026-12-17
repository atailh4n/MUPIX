/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
OUTPUT_FORMAT(elf32-i386)
ENTRY(_start)

/*
 * The ELF header and program header table are part of the first PT_LOAD
 * (PHDRS ... FILEHDR PHDRS): the kernel maps that segment, so the program
 * headers are readable at run time and the auxiliary vector's AT_PHDR can
 * point at them (sdk/ABI.md section 2.4).  Every section stays page
 * aligned, so a PT_LOAD never shares a page with another.
 *
 * PT_TLS describes .tdata/.tbss for a libc that sets up thread-local
 * storage (musl on i386 reads it through AT_PHDR and installs it with
 * set_thread_area).  The kernel does not interpret it.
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
        /* crti/crtn prologue/epilogue fragments of .init/.fini. */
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
        /*
         * Constructor/destructor tables.  A C runtime (musl) runs them
         * from __libc_start_main and exit(); i386 has no gp, but lld does
         * not synthesize these boundaries for a custom linker script.
         */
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

    /*
     * Thread-local storage: .tdata is initialized, .tbss occupies no file
     * space.  Both are part of the data PT_LOAD (the loader zero-fills the
     * .tbss tail) and together form PT_TLS.
     */
    .tdata : ALIGN(8)
    {
        *(.tdata*)
    } :data :tls

    .tbss : ALIGN(8)
    {
        *(.tbss*)
    } :data :tls

    /DISCARD/ : {
        *(.comment)
        *(.note*)
        *(.eh_frame*)
    }
}
