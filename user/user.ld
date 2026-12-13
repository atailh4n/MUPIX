OUTPUT_FORMAT(elf32-i386)
ENTRY(_start)

/*
 * The ELF header and program header table are part of the first PT_LOAD
 * (PHDRS ... FILEHDR PHDRS): the kernel maps that segment, so the program
 * headers are readable at run time and the auxiliary vector's AT_PHDR can
 * point at them (sdk/ABI.md section 2.4).  Every section stays page
 * aligned, so a PT_LOAD never shares a page with another.
 */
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
    } :rodata

    .data : ALIGN(4K)
    {
        *(.data*)
    } :data

    .bss : ALIGN(4K)
    {
        *(COMMON)
        *(.bss*)
    } :data
}
