// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * i386 userspace C runtime entry (_start) and 6-argument syscall stub.
 */
.code32
.section .text
.globl _start
.type _start, @function
_start:
    /*
     * The i386 ABI requires %esp to be 16-byte aligned at every call
     * instruction.  The initial stack pointer comes from the kernel and is
     * not guaranteed to be aligned, and clang emits aligned SSE moves
     * (movdqa) for struct copies - a misaligned stack is a #GP.
     *
     * ebx keeps the original stack pointer (argc/argv/envp live there);
     * it is callee-saved, so the calls below preserve it.
     */
    movl %esp, %ebx

    /* Seed the stack-protector canary before any protected C function. */
    andl $-16, %esp
    subl $8, %esp                 /* call site ends 16-byte aligned */
    pushl $4
    pushl $__stack_chk_guard
    call getrandom
    addl $16, %esp

    cmpl $0, __stack_chk_guard
    jne .Lguard_ok
    movl $0x9e3779b9, __stack_chk_guard
.Lguard_ok:
    movl %ebx, %esp               /* back to argc/argv/envp */
    movl (%esp), %eax             /* argc */
    leal 4(%esp), %ecx            /* argv */
    leal 4(%ecx,%eax,4), %edx      /* envp = argv + (argc + 1) * 4 */

    /*
     * Align, then leave 4 bytes so that the three argument pushes end on a
     * 16-byte boundary: main then sees %esp == 12 (mod 16), the state the
     * ABI promises at function entry.
     */
    andl $-16, %esp
    subl $4, %esp
    pushl %edx
    pushl %ecx
    pushl %eax
    call main
    pushl %eax
    call exit
    hlt
.size _start, . - _start

/*
 * uintptr_t __syscall6_raw(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c,
 *                          uintptr_t d, uintptr_t e, uintptr_t f);
 */
.globl __syscall6_raw
.type __syscall6_raw, @function
__syscall6_raw:
    pushl %ebp
    pushl %ebx
    pushl %esi
    pushl %edi
    movl 20(%esp), %eax
    movl 24(%esp), %ebx
    movl 28(%esp), %ecx
    movl 32(%esp), %edx
    movl 36(%esp), %esi
    movl 40(%esp), %edi
    movl 44(%esp), %ebp
    int $0x80
    popl %edi
    popl %esi
    popl %ebx
    popl %ebp
    ret
.size __syscall6_raw, . - __syscall6_raw
