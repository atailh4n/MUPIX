// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * amd64 sigreturn trampoline (S2).
 *
 * The kernel returns a signal handler to this address.  On entry rsp
 * points at the signum word of the kernel-built frame, so the frame base
 * is one word below; SYS_SIGRETURN (112) restores the interrupted context
 * and this code is never reached again.  A failing sigreturn kills the
 * process, so ud2 is only a safety net.
 */
.section .text

.globl __sigreturn_trampoline
.type __sigreturn_trampoline, @function
__sigreturn_trampoline:
    movq %rsp, %rdi
    movq $112, %rax
    syscall
    ud2
.size __sigreturn_trampoline, . - __sigreturn_trampoline
