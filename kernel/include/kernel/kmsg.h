/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_KMSG_H
#define KERNEL_KMSG_H
#define KMSG_CAPACITY 8192

#include <stdint.h>
#include <stddef.h>

void kmsg_init(void);
void kmsg_emit_char(char c, uint8_t color);
void kmsg_emit(const char *s, uint8_t color);
size_t kmsg_read(char *out, size_t cap, uint8_t *colors);
size_t kmsg_used(void);

#endif
