/*
 * User-fault demo (R6a).
 *
 * Loads from 0x40000, which is below USER_TOP but not mapped in this
 * address space (only the code page at 0x10000 and the stack page at
 * 0x20000 are).  The trap handler must print a diagnostic and kill only
 * this task; the kernel keeps running.
 */

    .section .text
    .globl _start
_start:
    li      a0, 0x40000
    ld      a1, 0(a0)
1:
    j       1b
