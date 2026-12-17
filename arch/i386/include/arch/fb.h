/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_I386_FB_H
#define ARCH_I386_FB_H

#include <kernel/fb.h>

/**
 * i386 framebuffer bring-up
 *
 * arch_fb_init() takes the Multiboot framebuffer description (if the
 * bootloader supplied one), maps the linear framebuffer through the
 * device MMIO window and hands a struct fb_info to the generic drawing
 * core (kernel/drivers/fb.c).  Without one it tries virtio-gpu; when
 * neither exists the boot stays on VGA text exactly as before.
 */

struct multiboot_info;

/*
 * arch_fb_init - Map and adopt the Multiboot framebuffer
 * @mb_info: the Multiboot info structure (already translated to a
 *           virtual address), or NULL
 *
 * Returns true when a framebuffer was mapped and adopted.  It must run
 * after mmio_init() (the window's page tables) and before the console is
 * brought up, so the console can pick the framebuffer text path.
 */
bool arch_fb_init(const struct multiboot_info *mb_info);

#endif /* ARCH_I386_FB_H */
