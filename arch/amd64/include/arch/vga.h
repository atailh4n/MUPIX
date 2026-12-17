/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_VGA_H
#define ARCH_VGA_H

#include <stdint.h>

#define VGA_WHITE 0x0F

void vga_enable(int enabled);
int vga_is_enabled(void);
void vga_clear_screen(void);
void print_char(char c, uint8_t color);

#endif /* ARCH_VGA_H */
