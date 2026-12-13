OUTPUT_ARCH(riscv)
ENTRY(_start)

/*
 * OpenSBI loads the S-mode payload at 0x80200000 on QEMU virt and jumps
 * there with paging off, so the kernel is linked identity-mapped at that
 * address.  .text.boot is placed first so _start is exactly at the load
 * address.
 */

SECTIONS
{
    . = 0x80200000;

    __kernel_start = .;

    .text.boot : {
        KEEP(*(.text.boot))
    }

    .text : {
        *(.text*)
    }

    .rodata : {
        *(.rodata*)
    }

    .data : {
        *(.data*)
    }

    .bss : ALIGN(8) {
        __bss_start = .;
        *(.bss*)
        *(COMMON)
        . = ALIGN(8);
        __bss_end = .;
    }

    __kernel_end = .;

    /* Non-alloc metadata must not end up in the loaded image. */
    /DISCARD/ : {
        *(.riscv.attributes)
        *(.eh_frame*)
        *(.comment)
        *(.note*)
    }
}
