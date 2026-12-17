/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_AMD64_CONSOLE_H
#define ARCH_AMD64_CONSOLE_H

void arch_console_init(void);
void arch_console_putc(char c);
void arch_console_clear(void);
char arch_console_getc(void);

#endif /* ARCH_AMD64_CONSOLE_H */
