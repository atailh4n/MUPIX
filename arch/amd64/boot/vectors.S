// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * amd64 IDT entry stubs, common trap/IRQ dispatcher, and user-frame return.
 *
 * Stack layout entering isr_common_stub (after stub pushes err_code & int_no):
 *   0(%rsp)  = int_no
 *   8(%rsp)  = err_code
 *  16(%rsp)  = rip
 *  24(%rsp)  = cs      (bit 0..1 = CPL; non-zero => came from Ring 3)
 *  32(%rsp)  = rflags
 *  40(%rsp)  = rsp
 *  48(%rsp)  = ss
 */

    .section .text
    .code64

.macro ISR_NOERR num
    .globl isr\num
isr\num:
    pushq   $0
    pushq   $\num
    jmp     isr_common_stub
.endm

.macro ISR_ERR num
    .globl isr\num
isr\num:
    pushq   $\num
    jmp     isr_common_stub
.endm

/* CPU exceptions 0..31 */
ISR_NOERR 0
ISR_NOERR 1
ISR_NOERR 2
ISR_NOERR 3
ISR_NOERR 4
ISR_NOERR 5
ISR_NOERR 6
ISR_NOERR 7
ISR_ERR   8
ISR_NOERR 9
ISR_ERR   10
ISR_ERR   11
ISR_ERR   12
ISR_ERR   13
ISR_ERR   14
ISR_NOERR 15
ISR_NOERR 16
ISR_ERR   17
ISR_NOERR 18
ISR_NOERR 19
ISR_NOERR 20
ISR_ERR   21
ISR_NOERR 22
ISR_NOERR 23
ISR_NOERR 24
ISR_NOERR 25
ISR_NOERR 26
ISR_NOERR 27
ISR_NOERR 28
ISR_ERR   29
ISR_ERR   30
ISR_NOERR 31

/* Hardware IRQs (32..47) + LAPIC timer (48) + int 0x80 (128) + IPIs (254..255) */
ISR_NOERR 32
ISR_NOERR 33
ISR_NOERR 34
ISR_NOERR 35
ISR_NOERR 36
ISR_NOERR 37
ISR_NOERR 38
ISR_NOERR 39
ISR_NOERR 40
ISR_NOERR 41
ISR_NOERR 42
ISR_NOERR 43
ISR_NOERR 44
ISR_NOERR 45
ISR_NOERR 46
ISR_NOERR 47
ISR_NOERR 48
ISR_NOERR 128
ISR_NOERR 254
ISR_NOERR 255

isr_common_stub:
    /* Swap GS if we came from Ring 3 (CS.RPL != 0). */
    testb   $3, 24(%rsp)
    jz      1f
    swapgs
1:
    pushq   %rax
    pushq   %rbx
    pushq   %rcx
    pushq   %rdx
    pushq   %rsi
    pushq   %rdi
    pushq   %rbp
    pushq   %r8
    pushq   %r9
    pushq   %r10
    pushq   %r11
    pushq   %r12
    pushq   %r13
    pushq   %r14
    pushq   %r15

    cld
    movq    %rsp, %rdi
    call    idt_dispatch

    popq    %r15
    popq    %r14
    popq    %r13
    popq    %r12
    popq    %r11
    popq    %r10
    popq    %r9
    popq    %r8
    popq    %rbp
    popq    %rdi
    popq    %rsi
    popq    %rdx
    popq    %rcx
    popq    %rbx
    popq    %rax

    /* Swap GS back if returning to Ring 3. */
    cli
    testb   $3, 24(%rsp)
    jz      2f
    swapgs
2:
    addq    $16, %rsp               /* drop int_no and err_code */
    iretq

/*
 * void arch_resume_user_frame(const struct regs *r)
 *
 * Copies the prepared 176-byte Ring-3 frame onto the top of the current
 * task's kernel stack, switches GS to user via swapgs, pops all GPRs and
 * enters Ring 3 via iretq.  Never returns.
 */
    .globl arch_resume_user_frame
    .type arch_resume_user_frame, @function
arch_resume_user_frame:
    cli
    movq    %rdi, %rsi              /* source: const struct regs *r */
    movq    %gs:8, %rdx             /* current CPU's kernel_stack_top */
    subq    $176, %rdx              /* space for struct regs (22 * 8) */

    /*
     * The source is a local variable LOWER on this same kernel stack, so
     * source and destination overlap with destination above source.  A
     * forward copy would overwrite its own unread tail (it corrupted
     * rflags/rsp/ss and made iretq #GP), so copy backwards: with
     * dst > src, reading from the top down is safe.
     */
    leaq    176(%rdi), %rsi
    leaq    176(%rdx), %rdi
    movl    $22, %ecx
    std
    rep     movsq
    cld                    /* DF must be clear for everything else */

    movq    %rdx, %rsp              /* switch to fresh frame at top of kstack */

    popq    %r15
    popq    %r14
    popq    %r13
    popq    %r12
    popq    %r11
    popq    %r10
    popq    %r9
    popq    %r8
    popq    %rbp
    popq    %rdi
    popq    %rsi
    popq    %rdx
    popq    %rcx
    popq    %rbx
    popq    %rax

    swapgs
    addq    $16, %rsp               /* drop int_no and err_code */
    iretq
    .size arch_resume_user_frame, . - arch_resume_user_frame
