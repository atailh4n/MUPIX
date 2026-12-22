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

/*
 * The interrupted CS cannot tell us which GS base is active between
 * SYSCALL and SWAPGS, or between SWAPGS and IRETQ. These three gates
 * switch stacks in hardware and avoid GS entirely.
 *
 * An NMI may interrupt a lock holder. Count it without calling C,
 * changing registers or touching the interrupted stack. IRETQ restores
 * RFLAGS (including flags changed by INC) and unblocks subsequent NMIs.
 */
    .pushsection .bss
    .balign 8
    .globl amd64_nmi_count
amd64_nmi_count:
    .zero 8
    .popsection

    .globl isr2
isr2:
    lock incq amd64_nmi_count(%rip)
    iretq

    /* Both fatal entries arrive with IF clear. Normalize to six qwords
     * (error, RIP, CS, RFLAGS, RSP, SS) for 16-byte call alignment. */
    .globl isr18
isr18:
    pushq   $0
    movl    $18, %edi
    jmp     .Lfatal_ist
    .globl isr8
isr8:
    movl    $8, %edi
.Lfatal_ist:
    cld
    cmpb    $0, arch_smap_enabled(%rip)
    jz      1f
    .byte   0x0f, 0x01, 0xca        /* clac */
1:
    movq    8(%rsp), %rsi
    movq    32(%rsp), %rdx
    call    amd64_fatal_ist
    ud2

/* Remaining CPU exceptions 0..31 */
ISR_NOERR 0
ISR_NOERR 1
ISR_NOERR 3
ISR_NOERR 4
ISR_NOERR 5
ISR_NOERR 6
ISR_NOERR 7
ISR_NOERR 9
ISR_ERR   10
ISR_ERR   11
ISR_ERR   12
ISR_ERR   13
ISR_ERR   14
ISR_NOERR 15
ISR_NOERR 16
ISR_ERR   17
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

/* PCIe MSI vectors (64..95 -> logical IRQs 32..63) */
ISR_NOERR 64
ISR_NOERR 65
ISR_NOERR 66
ISR_NOERR 67
ISR_NOERR 68
ISR_NOERR 69
ISR_NOERR 70
ISR_NOERR 71
ISR_NOERR 72
ISR_NOERR 73
ISR_NOERR 74
ISR_NOERR 75
ISR_NOERR 76
ISR_NOERR 77
ISR_NOERR 78
ISR_NOERR 79
ISR_NOERR 80
ISR_NOERR 81
ISR_NOERR 82
ISR_NOERR 83
ISR_NOERR 84
ISR_NOERR 85
ISR_NOERR 86
ISR_NOERR 87
ISR_NOERR 88
ISR_NOERR 89
ISR_NOERR 90
ISR_NOERR 91
ISR_NOERR 92
ISR_NOERR 93
ISR_NOERR 94
ISR_NOERR 95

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
    cmpb    $0, arch_smap_enabled(%rip)
    jz      3f
    .byte   0x0f, 0x01, 0xca        /* clac */
3:
    movq    %rsp, %rdi
    call    idt_dispatch

    /* Deliver a pending signal before returning to Ring 3. */
    movq    %rsp, %rdi
    call    arch_user_return_signal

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
 * Reserve a fresh frame below the active stack. The source may be a
 * local in execve_kernel, overlapping the top of this kernel stack.
 * iretq consumes the frame and restores the user stack pointer.
 */
    .globl arch_resume_user_frame
    .type arch_resume_user_frame, @function
arch_resume_user_frame:
    cli
    movq    %rdi, %rsi              /* source: const struct regs *r */
    subq    $176, %rsp              /* struct regs (22 * 8) */
    movq    %rsp, %rdi
    movl    $22, %ecx
    cld
    rep     movsq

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
