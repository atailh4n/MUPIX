/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_AMD64_SERIAL_H
#define ARCH_AMD64_SERIAL_H

#include <stdint.h>
#include <arch/io.h>

/*
 * Real-hardware-safe 16550 COM1 serial driver.
 *
 * Modern PCs frequently have no physical COM1 UART; reading port 0x3FD then
 * returns 0xFF (floating bus) or 0x00.  Probing via the 16550 loopback test
 * ensures serial_write_char() never hangs and serial_has_data() never floods
 * the keyboard input path with 0xFF bytes when no UART is installed.
 */

#define COM1 0x3F8

void serial_init(void);
int serial_present(void);
void serial_write_char(char c);
int serial_has_data(void);
char serial_read_char(void);

#endif /* ARCH_AMD64_SERIAL_H */
