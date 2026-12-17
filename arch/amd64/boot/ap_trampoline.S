// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * amd64 AP (Application Processor) SMP trampoline.
 *
 * Copied by smp.c to physical 0x8000 (SIPI vector 0x08).  Transitions:
 *   16-bit Real Mode -> 32-bit Protected Mode -> 64-bit Long Mode -> higher half.
 *
 * Mailbox written by smp.c at fixed physical addresses (0x8F00..0x8F28):
 *   0x8F00: uint64_t cr3_phys      (kernel PML4 physical address)
 *   0x8F08: uint64_t stack_top     (AP higher-half stack pointer)
 *   0x8F10: uint64_t entry64       (higher-half C entry: smp_ap_entry)
 *   0x8F18: uint64_t cpu_ptr       (struct cpu * argument in %rdi)
 *   0x8F20: uint32_t efer_extra    (EFER.NXE bit if supported, else 0)
 */

.set TRAMP_BASE,      0x8000
.set MAILBOX_CR3,     0x8F00
.set MAILBOX_STACK,   0x8F08
.set MAILBOX_ENTRY,   0x8F10
.set MAILBOX_CPU,     0x8F18
.set MAILBOX_EFER,    0x8F20

    .section .rodata
    .align 16
    .globl ap_trampoline_start
    .globl ap_trampoline_end

ap_trampoline_start:
    .code16
    cli
    cld
    xorw    %ax, %ax
    movw    %ax, %ds
    movw    %ax, %es
    movw    %ax, %ss

    lgdtl   (TRAMP_BASE + (ap_gdt_ptr - ap_trampoline_start))

    movl    %cr0, %eax
    orl     $1, %eax
    movl    %eax, %cr0

    ljmpl   $0x08, $(TRAMP_BASE + (ap_pm32 - ap_trampoline_start))

    .code32
ap_pm32:
    movw    $0x10, %ax
    movw    %ax, %ds
    movw    %ax, %es
    movw    %ax, %ss
    movw    %ax, %fs
    movw    %ax, %gs

    /* Enable PAE (CR4.PAE). */
    movl    %cr4, %eax
    orl     $(1 << 5), %eax
    movl    %eax, %cr4

    /* Load kernel PML4 physical address into CR3. */
    movl    MAILBOX_CR3, %eax
    movl    %eax, %cr3

    /* Enable IA32_EFER.LME (plus NXE if supported on BSP). */
    movl    $0xC0000080, %ecx
    rdmsr
    orl     $(1 << 8), %eax
    orl     MAILBOX_EFER, %eax
    wrmsr

    /* Enable paging + write-protect. */
    movl    %cr0, %eax
    orl     $((1 << 31) | (1 << 16)), %eax
    movl    %eax, %cr0

    /* Far jump to 64-bit code segment (0x18). */
    ljmpl   $0x18, $(TRAMP_BASE + (ap_lm64 - ap_trampoline_start))

    .code64
ap_lm64:
    movw    $0x10, %ax
    movw    %ax, %ds
    movw    %ax, %es
    movw    %ax, %ss
    xorw    %ax, %ax
    movw    %ax, %fs
    movw    %ax, %gs

    movq    MAILBOX_STACK, %rsp
    xorq    %rbp, %rbp
    movq    MAILBOX_CPU, %rdi
    movq    MAILBOX_ENTRY, %rax
    call    *%rax

1:  cli
    hlt
    jmp     1b

    .align 8
ap_gdt:
    .quad 0x0000000000000000        /* 0x00: null */
    .quad 0x00CF9A000000FFFF        /* 0x08: 32-bit flat code */
    .quad 0x00CF92000000FFFF        /* 0x10: 32/64-bit flat data */
    .quad 0x00AF9A000000FFFF        /* 0x18: 64-bit flat code */
ap_gdt_end:

ap_gdt_ptr:
    .word (ap_gdt_end - ap_gdt - 1)
    .long (TRAMP_BASE + (ap_gdt - ap_trampoline_start))

ap_trampoline_end:
