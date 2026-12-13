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
}

SECTIONS
{
    . = 0x400000 + SIZEOF_HEADERS;

    .text : ALIGN(4K)
    {
        *(.text*)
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
    } :data

    .bss : ALIGN(4K)
    {
        *(COMMON)
        *(.bss*)
        *(.sbss*)
    } :data

    /DISCARD/ : {
        *(.comment)
        *(.note*)
        *(.eh_frame*)
    }
}
