// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * AP trampoline (i386, real mode -> protected mode -> higher half).
 * Copied by BSP to physical 0x8000 (SIPI vector 0x08).
 */
#define TRAMP_ADDR 0x8000
#define PARAM_OFF  0x0F00
#define RM_STACK   0x0EF0
#define ABS(label) (TRAMP_ADDR + ((label) - ap_trampoline_start))

.section .text
.code16

.globl ap_trampoline_start
.globl ap_trampoline_end
.globl ap_trampoline_cr3
.globl ap_trampoline_esp
.globl ap_trampoline_entry
.globl ap_trampoline_index

ap_trampoline_start:
    cli
    cld
    xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw $RM_STACK, %sp

    lgdt ABS(gdt_desc)

    movl %cr0, %eax
    orl $1, %eax
    movl %eax, %cr0

    ljmpl $0x08, $ABS(pm32)

.code32
pm32:
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw %ax, %fs
    movw %ax, %gs

    movl ABS(ap_trampoline_cr3), %eax
    movl %eax, %cr3

    /* Enable PG (bit 31) and WP (bit 16). */
    movl %cr0, %eax
    orl $0x80010000, %eax
    movl %eax, %cr0

    movl ABS(ap_trampoline_esp), %esp
    pushl ABS(ap_trampoline_index)
    pushl $0
    pushl $0x08
    pushl ABS(ap_trampoline_entry)
    lret

.align 8
gdt:
    .quad 0
    /* 0x08: 32-bit flat code */
    .word 0xFFFF, 0x0000
    .byte 0x00, 0x9A, 0xCF, 0x00
    /* 0x10: 32-bit flat data */
    .word 0xFFFF, 0x0000
    .byte 0x00, 0x92, 0xCF, 0x00
gdt_end:
gdt_desc:
    .word gdt_end - gdt - 1
    .long ABS(gdt)

.org ap_trampoline_start + PARAM_OFF
ap_trampoline_cr3:   .long 0
ap_trampoline_esp:   .long 0
ap_trampoline_entry: .long 0
ap_trampoline_index: .long 0

ap_trampoline_end:
