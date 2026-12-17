/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_CONSOLE_H
#define KERNEL_CONSOLE_H

#include <stdint.h>
#include <stddef.h>

/**
 * Console subsystem.
 *
 * Single, backend-agnostic output path for the kernel.  The generic
 * console owns locking, the kernel log ring and formatting; each arch
 * provides a tiny backend:
 *
 *   arch_console_init()      bring up the hardware (VGA+serial, SBI, ...)
 *   arch_console_putc(c)     write one character (no newline translation)
 *   arch_console_getc()      read one character, or block
 *
 * Nothing above the backend knows whether the output is VGA, an 8250
 * UART or an SBI debug console.
 */

void console_init(void);
void console_putc(char c);
void console_puts(const char *s);
/*
 * console_write - Write exactly @len bytes (they need not be NUL
 * terminated) while holding the console lock once.  This is the atomic
 * form used by the console object: one write(2) from a process reaches
 * the hardware as one uninterrupted run of bytes, not one lock/unlock per
 * character (which an interrupt or another CPU could interleave).
 */
void console_write(const char *buf, size_t len);
/* Clear the console output device. */
void console_clear(void);
/* Prints sizeof(uintptr_t)*2 hex digits: 8 on i386, 16 on riscv64. */
void console_put_hex(uintptr_t value);
/* Prints an unsigned 32-bit value in decimal. */
void console_putdec(uint32_t value);
char console_getc(void);

/*
 * Console object (kernel/console/console_obj.c).
 *
 * A handle-able object whose read operation returns console input (one
 * byte, blocking exactly like syscall 11) and whose write operation prints
 * through console_putc().  fds 0/1/2 are installed as console handles at
 * user-mode entry (fd_install_console_std in kernel/fs/fd.c).
 */
struct object_header;
struct object_type;

/* Register the type; called from console_init(). */
void console_object_init(void);

/* The "console" object type descriptor. */
struct object_type *console_object_type(void);

/* Type operations used by the fd layer's read/write dispatch. */
int console_object_read(struct object_header *object, void *buf, size_t len,
                        size_t *done);

/*
 * console_input_read - Read console input into @buf (the read body)
 *
 * Shared by the console object's read and by display_read_input (the
 * display capability's input path).  Blocks by yielding until a character
 * arrives, writes exactly one byte to @buf (bracketed for riscv64's SUM)
 * and returns 0 with *done == 1, or a negative errno (-ENODEV when the
 * platform has no input source).
 */
int console_input_read(void *buf, size_t len, size_t *done);
int console_object_write(struct object_header *object, const void *buf,
                         size_t len, size_t *done);

/* ---- arch backend (implemented per architecture) ---- */
void arch_console_init(void);
void arch_console_putc(char c);
void arch_console_clear(void);
char arch_console_getc(void);

#endif /* KERNEL_CONSOLE_H */
