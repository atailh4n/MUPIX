// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * i386 Multiboot bootstrap, higher-half transition, GDT/TSS flush helpers.
 */
.code32

#define KERNEL_VIRT_BASE   0xC0000000
#define BOOTSTRAP_MAP_MB   64
#define BOOTSTRAP_PT_COUNT (BOOTSTRAP_MAP_MB / 4)

#define MULTIBOOT_PAGE_ALIGN   (1 << 0)
#define MULTIBOOT_MEMORY_INFO  (1 << 1)
#define MULTIBOOT_VIDEO_MODE   (1 << 2)
#define MULTIBOOT_HEADER_FLAGS (MULTIBOOT_PAGE_ALIGN | MULTIBOOT_MEMORY_INFO | MULTIBOOT_VIDEO_MODE)
#define MULTIBOOT_MAGIC        0x1BADB002
#define MULTIBOOT_CHECKSUM     (-(MULTIBOOT_MAGIC + MULTIBOOT_HEADER_FLAGS))

.section .multiboot, "a"
.align 4
    .long MULTIBOOT_MAGIC
    .long MULTIBOOT_HEADER_FLAGS
    .long MULTIBOOT_CHECKSUM
    .long 0     /* header_addr */
    .long 0     /* load_addr */
    .long 0     /* load_end_addr */
    .long 0     /* bss_end_addr */
    .long 0     /* entry_addr */
    .long 0     /* video mode: linear graphics */
    .long 1024  /* width */
    .long 768   /* height */
    .long 32    /* depth */

.section .text
.globl _start
.type _start, @function
_start:
    cli
    cld
    movl $(boot_stack_top - KERNEL_VIRT_BASE), %esp
    andl $-16, %esp

    pushl %ebx   /* Multiboot info physical address */
    pushl %eax   /* Multiboot magic */

    /* Zero bootstrap page directory. */
    movl $(boot_page_directory - KERNEL_VIRT_BASE), %edi
    xorl %eax, %eax
    movl $1024, %ecx
    rep stosl

    /* Identity-map [0, 64 MiB) and direct-map at 0xC0000000. */
    movl $(boot_page_tables - KERNEL_VIRT_BASE), %esi
    movl $(boot_page_directory - KERNEL_VIRT_BASE), %edi
    leal (768 * 4)(%edi), %ebp
    xorl %ebx, %ebx
    movl $BOOTSTRAP_PT_COUNT, %ecx

.Lbuild_tables:
    pushl %ecx
    pushl %edi
    movl %esi, %edi
    movl %ebx, %eax
    movl $1024, %ecx
.Lfill_table:
    movl %eax, %edx
    orl $3, %edx
    movl %edx, (%edi)
    addl $0x1000, %eax
    addl $4, %edi
    decl %ecx
    jnz .Lfill_table
    popl %edi

    movl %esi, %eax
    orl $3, %eax
    movl %eax, (%edi)
    movl %eax, (%ebp)

    addl $4096, %esi
    addl $0x400000, %ebx
    addl $4, %edi
    addl $4, %ebp
    popl %ecx
    decl %ecx
    jnz .Lbuild_tables

    /* Load bootstrap CR3 and enable PG (bit 31) + WP (bit 16). */
    movl $(boot_page_directory - KERNEL_VIRT_BASE), %eax
    movl %eax, %cr3
    movl %cr0, %eax
    orl $0x80010000, %eax
    movl %eax, %cr0

    movl $higher_half_entry, %eax
    jmp *%eax

higher_half_entry:
    addl $KERNEL_VIRT_BASE, %esp
    popl %eax
    popl %ebx
    pushl %ebx
    pushl %eax

    call arch_init

.Lhang:
    cli
    hlt
    jmp .Lhang
.size _start, . - _start

.globl gdt_flush
.type gdt_flush, @function
gdt_flush:
    movl 4(%esp), %eax
    lgdt (%eax)
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %gs
    movw %ax, %ss
    movw $0x38, %ax
    movw %ax, %fs
    ljmp $0x08, $.Lflush
.Lflush:
    ret
.size gdt_flush, . - gdt_flush

.globl tss_flush
.type tss_flush, @function
tss_flush:
    /* Entry 5, GDT, RPL 0 (DPL 0 TSS descriptor). */
    movw $0x28, %ax
    ltr %ax
    ret
.size tss_flush, . - tss_flush

.section .bss
.align 16
boot_stack:
    .space 32768
boot_stack_top:

.align 4096
boot_page_directory:
    .space 4096
.align 4096
boot_page_tables:
    .space (BOOTSTRAP_PT_COUNT * 4096)
