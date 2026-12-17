// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * amd64 Multiboot2 entry and 32-bit -> 64-bit long mode bootstrap.
 *
 * Linked in .boot at physical 0x00100000 (identity mapped).  GRUB2 (UEFI
 * or Legacy BIOS) loads the ELF64 image by p_paddr and enters _start in
 * 32-bit protected mode with:
 *   EAX = 0x36D76289 (MULTIBOOT2_BOOTLOADER_MAGIC)
 *   EBX = physical address of Multiboot2 boot information structure
 */

.set MB2_MAGIC,        0xE85250D6
.set MB2_ARCH_I386,    0
.set MB2_HDR_LEN,      (mb2_header_end - mb2_header_start)
.set MB2_CHECKSUM,     -(MB2_MAGIC + MB2_ARCH_I386 + MB2_HDR_LEN)

.set KERNEL_VIRT_BASE, 0xFFFFFFFF80000000
.set DIRECT_MAP_BASE,  0xFFFF880000000000

.set PTE_P,            0x001
.set PTE_W,            0x002
.set PTE_PS,           0x080
.set PTE_FLAGS_2M,     (PTE_P | PTE_W | PTE_PS)
.set PTE_FLAGS_TBL,    (PTE_P | PTE_W)

/* ------------------------------------------------------------------ */
/* Multiboot2 Header (must lie in the first 32 KiB, 8-byte aligned)   */
/* ------------------------------------------------------------------ */
    .section .multiboot2, "a"
    .align 8
mb2_header_start:
    .long MB2_MAGIC
    .long MB2_ARCH_I386
    .long MB2_HDR_LEN
    .long MB2_CHECKSUM

    /* Optional Framebuffer Tag (type 5): ask GRUB for 1024x768x32 linear FB
     * (under UEFI GOP GRUB honors gfxpayload=keep or sets best 32-bpp mode). */
    .align 8
    .word 5                 /* type = framebuffer */
    .word 1                 /* flags = optional */
    .long 20                /* size */
    .long 1024              /* width */
    .long 768               /* height */
    .long 32                /* depth (bpp) */

    /* End Tag (type 0, size 8). */
    .align 8
    .word 0
    .word 0
    .long 8
mb2_header_end:

/* ------------------------------------------------------------------ */
/* 32-bit Bootstrap Code                                              */
/* ------------------------------------------------------------------ */
    .section .boot.text, "ax"
    .code32
    .globl _start
_start:
    cli
    cld

    /* Save Multiboot2 magic (EAX) and info physical pointer (EBX). */
    movl    %eax, mb2_saved_magic
    movl    %ebx, mb2_saved_info

    movl    $boot_stack_top_phys, %esp

    /* Verify CPUID and 64-bit Long Mode support (CPUID 0x80000001 EDX.LM). */
    movl    $0x80000000, %eax
    cpuid
    cmpl    $0x80000001, %eax
    jb      .Lno_long_mode
    movl    $0x80000001, %eax
    cpuid
    testl   $(1 << 29), %edx        /* LM bit */
    jz      .Lno_long_mode

    /* Remember whether NX (bit 20) is available for IA32_EFER.NXE. */
    xorl    %esi, %esi
    testl   $(1 << 20), %edx
    jz      1f
    movl    $(1 << 11), %esi        /* EFER.NXE */
1:
    /* Zero bootstrap page tables (7 * 4 KiB = 28 KiB). */
    movl    $boot_pml4, %edi
    xorl    %eax, %eax
    movl    $(7 * 1024), %ecx
    rep     stosl

    /*
     * Populate 4 Page Directories (boot_pd0..3) with 2048 x 2 MiB pages
     * covering physical [0, 4 GiB).
     */
    movl    $boot_pd0, %edi
    movl    $PTE_FLAGS_2M, %eax     /* low 32 bits of phys | flags */
    xorl    %edx, %edx              /* high 32 bits of phys */
    movl    $2048, %ecx
.Lfill_pd:
    movl    %eax, 0(%edi)
    movl    %edx, 4(%edi)
    addl    $0x200000, %eax
    adcl    $0, %edx
    addl    $8, %edi
    decl    %ecx
    jnz     .Lfill_pd

    /* Wire boot_pdpt_low[0..3] -> boot_pd0..3 (4 GiB). */
    movl    $(boot_pd0 + PTE_FLAGS_TBL), boot_pdpt_low + 0
    movl    $(boot_pd1 + PTE_FLAGS_TBL), boot_pdpt_low + 8
    movl    $(boot_pd2 + PTE_FLAGS_TBL), boot_pdpt_low + 16
    movl    $(boot_pd3 + PTE_FLAGS_TBL), boot_pdpt_low + 24

    /* Wire boot_pdpt_high[510..511] -> boot_pd0..1 (higher-half kernel 0..2 GiB). */
    movl    $(boot_pd0 + PTE_FLAGS_TBL), boot_pdpt_high + (510 * 8)
    movl    $(boot_pd1 + PTE_FLAGS_TBL), boot_pdpt_high + (511 * 8)

    /* Wire PML4:
     *   PML4[0]   = identity map [0, 4 GiB)
     *   PML4[272] = direct map   [0xFFFF880000000000, +4 GiB)
     *   PML4[511] = higher half  [0xFFFFFFFF80000000, +2 GiB)
     */
    movl    $(boot_pdpt_low  + PTE_FLAGS_TBL), boot_pml4 + (0 * 8)
    movl    $(boot_pdpt_low  + PTE_FLAGS_TBL), boot_pml4 + (272 * 8)
    movl    $(boot_pdpt_high + PTE_FLAGS_TBL), boot_pml4 + (511 * 8)

    /* Enable PAE (CR4.PAE = bit 5). */
    movl    %cr4, %eax
    orl     $(1 << 5), %eax
    movl    %eax, %cr4

    /* Load CR3 with boot_pml4 physical address. */
    movl    $boot_pml4, %eax
    movl    %eax, %cr3

    /* Enable IA32_EFER.LME (bit 8) and optional NXE (in %esi). */
    movl    $0xC0000080, %ecx
    rdmsr
    orl     $(1 << 8), %eax
    orl     %esi, %eax
    wrmsr

    /* Enable paging (CR0.PG) and write protect (CR0.WP). */
    movl    %cr0, %eax
    orl     $((1 << 31) | (1 << 16)), %eax
    movl    %eax, %cr0

    /* Load 64-bit bootstrap GDT and far-jump into 64-bit Long Mode. */
    lgdt    boot_gdt64_ptr
    ljmp    $0x08, $long_mode_start

.Lno_long_mode:
    cli
    hlt
    jmp     .Lno_long_mode

/* ------------------------------------------------------------------ */
/* 64-bit Bootstrap Trampoline -> Higher Half                         */
/* ------------------------------------------------------------------ */
    .code64
long_mode_start:
    movw    $0x10, %ax
    movw    %ax, %ds
    movw    %ax, %es
    movw    %ax, %ss
    xorw    %ax, %ax
    movw    %ax, %fs
    movw    %ax, %gs

    /* Load Multiboot2 arguments while .boot.data is still RIP-reachable. */
    movl    mb2_saved_magic(%rip), %edi
    movl    mb2_saved_info(%rip), %esi

    /* Jump into higher-half .text and switch to higher-half stack. */
    movabsq $.Lhigher_half, %rax
    jmp     *%rax

    .section .text, "ax"
.Lhigher_half:
    movabsq $(boot_stack_top_phys + KERNEL_VIRT_BASE), %rsp
    xorq    %rbp, %rbp

    call    arch_init

.Lhalt:
    cli
    hlt
    jmp     .Lhalt

/* ------------------------------------------------------------------ */
/* Bootstrap Data & Page Tables (physical .boot)                      */
/* ------------------------------------------------------------------ */
    .section .boot.rodata, "a"
    .align 16
boot_gdt64:
    .quad 0x0000000000000000        /* 0x00: null */
    .quad 0x00AF9A000000FFFF        /* 0x08: 64-bit kernel code (L=1, DPL=0) */
    .quad 0x00CF92000000FFFF        /* 0x10: 64-bit kernel data (DPL=0) */
boot_gdt64_end:

boot_gdt64_ptr:
    .word (boot_gdt64_end - boot_gdt64 - 1)
    .quad boot_gdt64

    .section .boot.data, "aw"
    .align 4
mb2_saved_magic:
    .long 0
mb2_saved_info:
    .long 0

    .section .boot.bss, "aw", @nobits
    .align 4096
    .globl boot_pml4
boot_pml4:
    .skip 4096
boot_pdpt_low:
    .skip 4096
boot_pdpt_high:
    .skip 4096
boot_pd0:
    .skip 4096
boot_pd1:
    .skip 4096
boot_pd2:
    .skip 4096
boot_pd3:
    .skip 4096

    .align 16
boot_stack_bottom_phys:
    .skip 32768
boot_stack_top_phys:
