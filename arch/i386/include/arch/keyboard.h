// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KEYBOARD_H
#define KEYBOARD_H


#ifndef KBD_BUFFER_SIZE
#define KBD_BUFFER_SIZE 128
#endif

#include <arch/idt.h>

void kbd_init(void);
void keyboard_handler(struct regs *r);
char kbd_getchar();

#endif
