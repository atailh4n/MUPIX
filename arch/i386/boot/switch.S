// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * i386 context switch: void switch_to_task(uintptr_t *old_esp, uintptr_t new_esp)
 */
.code32
.section .text
.globl switch_to_task
.type switch_to_task, @function
switch_to_task:
    pushl %ebp
    pushl %ebx
    pushl %esi
    pushl %edi

    movl 20(%esp), %eax   /* old_esp */
    movl 24(%esp), %edx   /* new_esp */

    movl %esp, (%eax)
    movl %edx, %esp

    popl %edi
    popl %esi
    popl %ebx
    popl %ebp
    ret
.size switch_to_task, . - switch_to_task
