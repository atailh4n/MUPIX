/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef VGA_H
#define VGA_H

#include <stdbool.h>
#include <stdint.h>

/* Physical address of the VGA text buffer; reach it via phys_to_virt(). */
#define VGA_PHYS 0xB8000


#define VGA_BLACK       0
#define VGA_GREEN       2
#define VGA_RED         4
#define VGA_LIGHT_GRAY  7
#define VGA_DARK_GRAY   8
#define VGA_YELLOW      14
#define VGA_WHITE       15


void print_char(char str, unsigned char color);
void vga_clear_screen(void);

/**
 * vga_mapping_ok - Probe the direct-mapped text buffer
 *
 * Writes a marker into the last text cell, reads it back and restores
 * the original contents. Returns false if the mapping is not writable.
 */
bool vga_mapping_ok(void);

#endif
