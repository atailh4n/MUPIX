/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_I386_CONSOLE_H
#define ARCH_I386_CONSOLE_H

/*
 * i386 console backend: 8250/16550 serial plus VGA text mode.  The
 * generic console (kernel/console/console.c) owns locking, formatting
 * and the kernel log; this is only the hardware write path.
 */

void arch_console_init(void);
void arch_console_putc(char c);
char arch_console_getc(void);

#endif /* ARCH_I386_CONSOLE_H */
