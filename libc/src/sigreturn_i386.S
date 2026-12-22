// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * i386 sigreturn trampoline (S2).
 *
 * The kernel returns a signal handler to this address.  On entry esp
 * points at the signum word of the kernel-built frame, so the frame base
 * is one word below; SYS_SIGRETURN (112) restores the interrupted context
 * and this code is never reached again.  A failing sigreturn kills the
 * process, so ud2 is only a safety net.
 */
.code32
.section .text

.globl __sigreturn_trampoline
.type __sigreturn_trampoline, @function
__sigreturn_trampoline:
    movl %esp, %ebx
    movl $112, %eax
    int $0x80
    ud2
.size __sigreturn_trampoline, . - __sigreturn_trampoline
