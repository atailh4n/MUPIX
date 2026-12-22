// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * i386 syscall entry (int 0x80).
 * Clears EFLAGS.DF immediately to satisfy the SysV ABI against user `std`.
 */
.code32
.section .text
.globl isr_syscall
.type isr_syscall, @function
isr_syscall:
    pushl $0
    pushl $0x80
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
    call syscall_handler
    addl $4, %esp

    /* Deliver a pending signal before returning to Ring 3. */
    pushl %esp
    call arch_user_return_signal
    addl $4, %esp

    /* Refresh LDT + sanitize saved user segment selectors before popping. */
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
.size isr_syscall, . - isr_syscall
