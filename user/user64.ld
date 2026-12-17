/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/* riscv64 userland linker script: the ELF64 counterpart of user.ld.
 *
 * The user image is linked at 4 MiB, well inside the Sv39 lower half
 * (USER_TOP = 0x4000000000).  Every section is page aligned so the
 * PT_LOAD segments never share a page (the ELF64 loader maps whole
 * pages per segment and rejects overlaps).
 *
 * The ELF header and program header table are part of the first PT_LOAD
 * (PHDRS ... FILEHDR PHDRS): the loader maps that segment, so the program
 * headers are readable at run time and the auxiliary vector's AT_PHDR can
 * point at them (sdk/ABI.md section 2.4).
 *
 * __global_pointer$ is the anchor crt0_riscv.S loads into gp under
 * .option norelax.  With -mno-relax the value is never used for
 * addressing, but the symbol must exist for the `la` to assemble.
 */
OUTPUT_FORMAT(elf64-littleriscv)
ENTRY(_start)

PHDRS
{
    text   PT_LOAD FILEHDR PHDRS FLAGS(5);
    rodata PT_LOAD FLAGS(4);
    data   PT_LOAD FLAGS(6);
    /* Initialized thread-local storage.  The kernel does not interpret
     * this segment (tp is user-owned, sdk/ABI.md 2.4.2): it is inside the
     * data PT_LOAD, so a libc finds it through AT_PHDR and copies it into
     * the TLS block it sets up. */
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
        *(.srodata*)
    } :rodata

    .data : ALIGN(4K)
    {
        __global_pointer$ = . + 0x800;
        *(.data*)
        *(.sdata*)
        /*
         * Constructor/destructor tables.  A C runtime (musl) runs them
         * from __libc_start_main and exit(), and refers to the four
         * boundaries through gp-relative (hidden) relocations, so they
         * must live next to __global_pointer$ and be defined here: lld
         * does not synthesize them for a custom linker script.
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
        *(.sbss*)
    } :data

    /*
     * Thread-local storage.  .tdata is initialized (file-backed), .tbss
     * occupies no file space: both are part of the data PT_LOAD above
     * (the loader zero-fills the .tbss tail) and together form PT_TLS.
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
