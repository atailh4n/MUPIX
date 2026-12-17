/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef PANIC_H
#define PANIC_H

/**
 * panic - Halt the kernel with a diagnostic message
 * @msg: The error message to display
 *
 * This function is the last resort when the kernel encounters an
 * unrecoverable error. It disables interrupts, prints the message through
 * the console, and hands control to the architecture's halt path (red VGA
 * screen + hlt on i386, SBI shutdown on riscv64).
 *
 * Context: Can be called from any context, but should be avoided in
 * interrupt handlers if possible.
 */
void panic(const char *msg);

/* ---- arch hooks (implemented per architecture) ---- */
/* Stop the world before anything is printed (cli / clear SIE). */
void arch_panic_prepare(void);
/* Last-resort output and halt; never returns. */
void arch_panic_halt(const char *msg) __attribute__((noreturn));

#endif
