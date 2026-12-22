/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
OUTPUT_ARCH(riscv)
ENTRY(_start)

/*
 * Higher-half riscv64 layout.
 *
 *   boot stub : identity 0x80200000, where OpenSBI jumps in S-mode with
 *               paging off (QEMU ignores e_entry and uses the fixed
 *               payload address, see the R2 probe in the report).
 *   kernel    : 0xFFFFFFFF80000000 (Sv39 high half), loaded physically
 *               right after the boot stub.
 *   direct map: 0xFFFFFFC000000000 + physical address (see paging.h).
 *
 * Every kernel section carries AT() physical load addresses, so QEMU's
 * ELF loader (which honours p_paddr) places the image at 0x802... while
 * the code is linked for the higher half.  .text.boot is the only part
 * linked at the identity address, because it runs before Sv39 is on.
 *
 * The kernel virtual base is exactly 0xFFFFFFFF80000000; the physical
 * base of the kernel image is whatever follows the boot stub.
 */

KERNEL_VIRT_BASE = 0xFFFFFFFF80000000;
KERNEL_PHYS_BASE = 0x80200000;

SECTIONS
{
    . = KERNEL_PHYS_BASE;
    __boot_start = .;

    /* Runs identity-mapped, with paging off.  Must contain _start. */
    .text.boot : {
        KEEP(*(.text.boot))
    }

    . = ALIGN(4096);

    /* Bootstrap page tables and the boot stack; zeroed by the stub. */
    .boot.data : {
        __boot_data_start = .;
        *(.boot.data)
        __boot_data_end = .;
    }

    . = ALIGN(4096);
    __boot_end = ABSOLUTE(.);

    /* ---------------- higher half ---------------- */

    . = KERNEL_VIRT_BASE;
    __kernel_start = .;

    .text : AT(ADDR(.text) - KERNEL_VIRT_BASE + __boot_end) ALIGN(4096) {
        __text_start = .;
        *(.text*)
        . = ALIGN(4096);
        __text_end = .;
    }

    .rodata : AT(ADDR(.rodata) - KERNEL_VIRT_BASE + __boot_end) ALIGN(4096) {
        __rodata_start = .;
        /* A split kernel has an empty interval, a bundled ELF has MUPIXFS. */
        __initrd_start = .;
        KEEP(*(.rodata.embedded_initrd))
        __initrd_end = .;
        *(.rodata*)
        . = ALIGN(8);
        __ex_table_start = .;
        KEEP(*(.ex_table))
        __ex_table_end = .;
        . = ALIGN(4096);
        __rodata_end = .;
    }

    .data : AT(ADDR(.data) - KERNEL_VIRT_BASE + __boot_end) ALIGN(4096) {
        __data_start = .;
        *(.data*)
        . = ALIGN(4096);
        __data_end = .;
    }

    .bss : AT(ADDR(.bss) - KERNEL_VIRT_BASE + __boot_end) ALIGN(4096) {
        __bss_start = .;
        *(.bss*)
        *(COMMON)
        . = ALIGN(4096);
        __bss_end = .;
    }

    . = ALIGN(4096);
    __kernel_end = .;

    __kernel_phys_start = __boot_end;
    __kernel_phys_end = __boot_end + (__kernel_end - __kernel_start);

    /* Non-alloc metadata must not end up in the loaded image. */
    /DISCARD/ : {
        *(.riscv.attributes)
        *(.eh_frame*)
        *(.comment)
        *(.note*)
    }
}
