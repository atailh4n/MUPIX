// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * riscv64 exception-table protected usercopy helpers.
 * Caller must have already enabled sstatus.SUM and checked USER_TOP bounds.
 */
.section .text

/*
 * int arch_usercopy_raw(void *dst, const void *src, size_t n)
 * Returns 0 on success, -1 on page fault.
 */
.globl arch_usercopy_raw
.type arch_usercopy_raw, @function
arch_usercopy_raw:
    beqz    a2, .Lrcopy_ok
.Lrcopy_loop:
1:
    lbu     t0, 0(a1)
2:
    sb      t0, 0(a0)
    addi    a0, a0, 1
    addi    a1, a1, 1
    addi    a2, a2, -1
    bnez    a2, .Lrcopy_loop
.Lrcopy_ok:
    li      a0, 0
    ret
.Lrcopy_fault:
    li      a0, -1
    ret
.size arch_usercopy_raw, . - arch_usercopy_raw

/*
 * int arch_strncpy_from_user_raw(char *dst, const char *src, size_t max)
 * Returns:
 *   > 0 : bytes copied including terminating NUL (<= max)
 *   -1  : fault
 *   -2  : truncated (string length >= max; dst[max-1] = '\0')
 */
.globl arch_strncpy_from_user_raw
.type arch_strncpy_from_user_raw, @function
arch_strncpy_from_user_raw:
    beqz    a2, .Lrstr_trunc
    li      t1, 0
.Lrstr_loop:
    bgeu    t1, a2, .Lrstr_trunc_nul
3:
    lbu     t0, 0(a1)
    sb      t0, 0(a0)
    addi    a0, a0, 1
    addi    a1, a1, 1
    addi    t1, t1, 1
    bnez    t0, .Lrstr_loop
    mv      a0, t1
    ret
.Lrstr_trunc_nul:
    sb      zero, -1(a0)
.Lrstr_trunc:
    li      a0, -2
    ret
.Lrstr_fault:
    li      a0, -1
    ret
.size arch_strncpy_from_user_raw, . - arch_strncpy_from_user_raw

.section .ex_table, "a"
.align 3
    .quad 1b, .Lrcopy_fault
    .quad 2b, .Lrcopy_fault
    .quad 3b, .Lrstr_fault
