/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_AMD64_FB_H
#define ARCH_AMD64_FB_H

#include <stdbool.h>
#include <stdint.h>
#include <arch/multiboot2.h>
#include <kernel/fb.h>

bool arch_fb_init(const mb2_parsed_t *mb2);
void arch_fb_flush(uint32_t x, uint32_t y, uint32_t w, uint32_t h);

#endif /* ARCH_AMD64_FB_H */
