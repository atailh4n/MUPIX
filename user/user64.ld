/* riscv64 userland linker script: the ELF64 counterpart of user.ld.
 *
 * The user image is linked at 4 MiB, well inside the Sv39 lower half
 * (USER_TOP = 0x4000000000).  Every section is page aligned so the
 * PT_LOAD segments never share a page (the ELF64 loader maps whole
 * pages per segment and rejects overlaps).
 *
 * __global_pointer$ is the anchor crt0_riscv.S loads into gp under
 * .option norelax.  With -mno-relax the value is never used for
 * addressing, but the symbol must exist for the `la` to assemble.
 */
OUTPUT_FORMAT(elf64-littleriscv)
ENTRY(_start)

SECTIONS
{
    . = 0x400000;

    .text : ALIGN(4K)
    {
        *(.text*)
    }

    .rodata : ALIGN(4K)
    {
        *(.rodata*)
        *(.srodata*)
    }

    .data : ALIGN(4K)
    {
        __global_pointer$ = . + 0x800;
        *(.data*)
        *(.sdata*)
    }

    .bss : ALIGN(4K)
    {
        *(COMMON)
        *(.bss*)
        *(.sbss*)
    }

    /DISCARD/ : {
        *(.comment)
        *(.note*)
        *(.eh_frame*)
    }
}
