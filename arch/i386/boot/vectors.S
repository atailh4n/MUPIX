// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * i386 interrupt/exception stubs (vectors 0..255).
 * Clears EFLAGS.DF and reloads ALL kernel data segments including %gs.
 */
.code32
.section .text

common_interrupt_handler:
    pushal
    pushl %ds
    pushl %es
    pushl %fs
    pushl %gs

    cld

    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %gs
    movw $0x38, %ax
    movw %ax, %fs

    pushl %esp
    call interrupt_handler
    addl $4, %esp

    /* Deliver a pending signal before returning to Ring 3. */
    pushl %esp
    call arch_user_return_signal
    addl $4, %esp

    /* Activate LDT and sanitize all saved user segment selectors. */
    pushl %esp
    call arch_user_return_gs
    addl $4, %esp

    popl %gs
    popl %fs
    popl %es
    popl %ds
    popal
    addl $8, %esp
    iretl

.macro vector_no_err n
.globl vector\n
vector\n:
    pushl $0
    pushl $\n
    jmp common_interrupt_handler
.endm

.macro vector_err n
.globl vector\n
vector\n:
    pushl $\n
    jmp common_interrupt_handler
.endm

/* Exceptions 0..31 */
vector_no_err 0
vector_no_err 1
vector_no_err 2
vector_no_err 3
vector_no_err 4
vector_no_err 5
vector_no_err 6
vector_no_err 7
vector_err    8
vector_no_err 9
vector_err    10
vector_err    11
vector_err    12
vector_err    13
vector_err    14
vector_no_err 15
vector_no_err 16
vector_err    17
vector_no_err 18
vector_no_err 19
vector_no_err 20
vector_err    21
vector_no_err 22
vector_no_err 23
vector_no_err 24
vector_no_err 25
vector_no_err 26
vector_no_err 27
vector_no_err 28
vector_err    29
vector_err    30
vector_no_err 31

/* IRQs and software vectors 32..255 */
.altmacro
.macro emit_irq n
    vector_no_err \n
.endm

.set idx, 32
.rept 224
    emit_irq %idx
    .set idx, idx + 1
.endr

.section .rodata
.align 4
.globl vectors
vectors:
.macro emit_vec_ptr n
    .long vector\n
.endm

.set idx, 0
.rept 256
    emit_vec_ptr %idx
    .set idx, idx + 1
.endr
