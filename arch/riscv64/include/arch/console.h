/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef __ARCH_RISCV64_CONSOLE_H
#define __ARCH_RISCV64_CONSOLE_H

#include <stdint.h>
#include <kernel/console.h>

/*
 * riscv64 console backend: the SBI debug console (DBCN) under OpenSBI.
 * The generic console in kernel/console/console.c owns locking,
 * formatting and the kernel log; this is only the hardware write path.
 */

void arch_console_init(void);
void arch_console_putc(char c);
char arch_console_getc(void);

/* Convenience printers used by the riscv64 boot code.  They are built
 * only for riscv64, so the i386 kernel image is unaffected.
 *
 * Deliberately distinct from the generic console_put_hex()/console_putdec():
 * these print a "0x" prefix with lowercase, minimal hex digits (and a full
 * 64-bit decimal), which the boot transcripts depend on. */
void console_puthex(uint64_t value);
void console_putdec64(uint64_t value);

#endif /* __ARCH_RISCV64_CONSOLE_H */
