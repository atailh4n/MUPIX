// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * riscv64 sigreturn trampoline (S2).
 *
 * The kernel returns a signal handler to this address (through ra).  sp
 * still points at the frame base; SYS_SIGRETURN (112) restores the
 * interrupted context and this code is never reached again.  A failing
 * sigreturn kills the process, so the illegal word is only a safety net.
 */
.section .text

.globl __sigreturn_trampoline
.type __sigreturn_trampoline, @function
__sigreturn_trampoline:
    mv      a0, sp
    li      a7, 112
    ecall
    .word   0
.size __sigreturn_trampoline, . - __sigreturn_trampoline
