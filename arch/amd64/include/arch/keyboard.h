/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_KEYBOARD_H
#define ARCH_KEYBOARD_H

void kbd_init(void);
void kbd_handle_irq(void);
char kbd_getchar(void);

#endif /* ARCH_KEYBOARD_H */
