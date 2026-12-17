// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * i386 exception-table protected usercopy helpers.
 *
 * Every memory access that can fault on an unmapped/concurrently-unmapped
 * user page is registered in .ex_table.  vm_handle_fault() looks up r->eip
 * in __ex_table_start..__ex_table_end and redirects to the fixup label,
 * returning -EFAULT instead of panicking ring 0.
 */
.code32
.section .text

/*
 * int arch_usercopy_raw(void *dst, const void *src, size_t n)
 * Returns 0 on success, -1 on fault.
 */
.globl arch_usercopy_raw
.type arch_usercopy_raw, @function
arch_usercopy_raw:
    pushl %esi
    pushl %edi
    movl 12(%esp), %edi   /* dst */
    movl 16(%esp), %esi   /* src */
    movl 20(%esp), %ecx   /* n */
    cld

    /* Copy 4 bytes at a time when possible. */
    movl %ecx, %edx
    shrl $2, %ecx
    jz .Lcopy_bytes
.Lcopy_dwords:
1:
    movsl
    decl %ecx
    jnz .Lcopy_dwords

.Lcopy_bytes:
    movl %edx, %ecx
    andl $3, %ecx
    jz .Lcopy_ok
.Lcopy_byte_loop:
2:
    movsb
    decl %ecx
    jnz .Lcopy_byte_loop

.Lcopy_ok:
    xorl %eax, %eax
    popl %edi
    popl %esi
    ret

.Lcopy_fault:
    movl $-1, %eax
    popl %edi
    popl %esi
    ret
.size arch_usercopy_raw, . - arch_usercopy_raw

/*
 * int arch_strncpy_from_user_raw(char *dst, const char *src, size_t max)
 * Copies NUL-terminated string into dst[0..max-1].
 * Returns:
 *   > 0 : bytes copied INCLUDING terminating NUL (<= max)
 *   -1  : fault
 *   -2  : truncated (string length >= max; dst[max-1] is NUL-terminated)
 */
.globl arch_strncpy_from_user_raw
.type arch_strncpy_from_user_raw, @function
arch_strncpy_from_user_raw:
    pushl %esi
    pushl %edi
    movl 12(%esp), %edi   /* dst */
    movl 16(%esp), %esi   /* src */
    movl 20(%esp), %ecx   /* max */
    xorl %edx, %edx       /* copied count */

    testl %ecx, %ecx
    jz .Lstr_trunc

.Lstr_loop:
    cmpl %ecx, %edx
    jae .Lstr_trunc_write_nul
3:
    movb (%esi,%edx,1), %al
    movb %al, (%edi,%edx,1)
    incl %edx
    testb %al, %al
    jnz .Lstr_loop

    movl %edx, %eax
    popl %edi
    popl %esi
    ret

.Lstr_trunc_write_nul:
    movb $0, -1(%edi,%ecx,1)
.Lstr_trunc:
    movl $-2, %eax
    popl %edi
    popl %esi
    ret

.Lstr_fault:
    movl $-1, %eax
    popl %edi
    popl %esi
    ret
.size arch_strncpy_from_user_raw, . - arch_strncpy_from_user_raw

.section .ex_table, "a"
.align 4
    .long 1b, .Lcopy_fault
    .long 2b, .Lcopy_fault
    .long 3b, .Lstr_fault
