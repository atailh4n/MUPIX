// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/fb.h>
#include <arch/mmio.h>
#include <arch/multiboot.h>
#include <arch/virtio_gpu.h>
#include <kernel/console.h>
#include <kernel/virtio_gpu.h>

/*
 * i386 framebuffer bring-up (see arch/fb.h).
 *
 * The linear framebuffer is device MMIO: VBE modes put it at or above
 * 0xE0000000 (QEMU's Bochs display: 0xFD000000), far above RAM, so it is
 * mapped through the device window (0xF8000000..0xFFFFFFFF, uncacheable,
 * kernel-only) with mmio_map() rather than reached through the direct
 * map.  The window is 128 MiB and the largest mode we request (1024x768
 * at 32 bpp) needs 3 MiB of it.
 *
 * The Multiboot colour info gives the channel positions and widths; a
 * bootloader that leaves them zero (a bug, but cheap to survive) gets the
 * conventional layout for its depth.
 */

/* Conventional layout, used only when the bootloader reports no masks. */
static void default_color_layout(uint32_t bpp, struct fb_info *fb)
{
    switch (bpp)
    {
    case 32: /* xRGB8888, byte order B,G,R,X */
        fb->red_pos = 16; fb->red_mask = 8;
        fb->green_pos = 8; fb->green_mask = 8;
        fb->blue_pos = 0; fb->blue_mask = 8;
        break;
    case 24: /* RGB888, byte order B,G,R */
        fb->red_pos = 16; fb->red_mask = 8;
        fb->green_pos = 8; fb->green_mask = 8;
        fb->blue_pos = 0; fb->blue_mask = 8;
        break;
    case 16: /* RGB565 */
        fb->red_pos = 11; fb->red_mask = 5;
        fb->green_pos = 5; fb->green_mask = 6;
        fb->blue_pos = 0; fb->blue_mask = 5;
        break;
    default:
        break;
    }
}

/* Does this channel layout describe anything a display could use? */
static bool color_layout_sane(const struct fb_info *fb)
{
    struct { uint8_t pos, mask; } ch[3] = {
        { fb->red_pos, fb->red_mask },
        { fb->green_pos, fb->green_mask },
        { fb->blue_pos, fb->blue_mask },
    };

    for (int i = 0; i < 3; i++)
    {
        /* An absent channel (mask 0) or one wider than the pixel is junk. */
        if (ch[i].mask == 0 || ch[i].mask > 8)
            return false;
        if ((uint32_t)ch[i].pos + ch[i].mask > fb->bpp)
            return false;

        for (int j = i + 1; j < 3; j++)
        {
            /* Overlapping channels cannot be right. */
            if (ch[i].pos < ch[j].pos + ch[j].mask &&
                ch[j].pos < ch[i].pos + ch[i].mask)
                return false;
        }
    }

    return true;
}

/*
 * Bootloaders get the colour info wrong often enough that it is
 * validated before use.  GRUB 2.12 + QEMU's Bochs VBE display, for
 * example, reports r0@0 g8@16 b8@8 for a 32-bpp mode whose real layout is
 * B,G,R,X: the fields are shifted, and the zero red mask gives it away.
 * A layout that fails color_layout_sane() is replaced by the conventional
 * one for the depth, and the boot line says so.
 */
static bool use_color_info(const multiboot_info_t *mb_info,
                           struct fb_info *fb)
{
    fb->red_pos = mb_info->color_info[0];
    fb->red_mask = mb_info->color_info[1];
    fb->green_pos = mb_info->color_info[2];
    fb->green_mask = mb_info->color_info[3];
    fb->blue_pos = mb_info->color_info[4];
    fb->blue_mask = mb_info->color_info[5];

    if (color_layout_sane(fb))
        return true;

    default_color_layout(fb->bpp, fb);
    return false;
}

static bool multiboot_fb_init(const multiboot_info_t *mb_info)
{
    if (mb_info->framebuffer_addr > 0xFFFFFFFFULL)
    {
        console_puts("[--] fb: above 4 GiB, not mappable on i386, no screen\n");
        return false;
    }

    struct fb_info fb;
    bool trust_color_info = true;

    fb.addr = 0;
    fb.phys = (phys_addr_t)mb_info->framebuffer_addr;
    fb.width = mb_info->framebuffer_width;
    fb.height = mb_info->framebuffer_height;
    fb.pitch = mb_info->framebuffer_pitch;
    fb.bpp = mb_info->framebuffer_bpp;
    fb.red_pos = 0; fb.red_mask = 0;
    fb.green_pos = 0; fb.green_mask = 0;
    fb.blue_pos = 0; fb.blue_mask = 0;

    if (fb.bpp != 16 && fb.bpp != 24 && fb.bpp != 32)
    {
        console_puts("[--] fb: unsupported depth, no screen\n");
        return false;
    }

    if (mb_info->color_info[1] != 0 || mb_info->color_info[3] != 0 ||
        mb_info->color_info[5] != 0)
    {
        if (!use_color_info(mb_info, &fb))
            trust_color_info = false;
    }
    else
    {
        default_color_layout(fb.bpp, &fb);
    }

    /*
     * Map the whole visible area: pitch * height bytes, not
     * width * height * bpp/8, because the pitch may include padding.
     */
    const uint64_t span = (uint64_t)fb.pitch * fb.height;
    if (span == 0 || span > (uint64_t)MMIO_WINDOW_SIZE)
    {
        console_puts("[--] fb: too large for the MMIO window, no screen\n");
        return false;
    }

    void *mapped = mmio_map((phys_addr_t)mb_info->framebuffer_addr,
                           (size_t)span, "framebuffer");
    if (!mapped)
    {
        console_puts("[--] fb: MMIO mapping failed, no screen\n");
        return false;
    }

    /* mmio_map returns the base plus the in-page offset of phys. */
    fb.addr = (uintptr_t)mapped;

    if (!fb_init(&fb))
    {
        console_puts("[--] fb: descriptor rejected, no screen\n");
        return false;
    }

    console_puts("[OK] fb: ");
    console_putdec(fb.width);
    console_puts("x");
    console_putdec(fb.height);
    console_puts("x");
    console_putdec(fb.bpp);
    console_puts(" at 0x");
    console_put_hex(fb.addr);
    console_puts(" pitch ");
    console_putdec(fb.pitch);
    console_puts(" type ");
    console_putdec(mb_info->framebuffer_type);
    console_puts(" (phys 0x");
    console_put_hex((uintptr_t)mb_info->framebuffer_addr);
    console_puts(", r");
    console_putdec(fb.red_mask);
    console_puts("@");
    console_putdec(fb.red_pos);
    console_puts(" g");
    console_putdec(fb.green_mask);
    console_puts("@");
    console_putdec(fb.green_pos);
    console_puts(" b");
    console_putdec(fb.blue_mask);
    console_puts("@");
    console_putdec(fb.blue_pos);
    console_puts(trust_color_info ? ")\n" : ", colour info ignored)\n");

    return true;
}

/*
 * Boot policy: a Multiboot linear framebuffer wins (it needs no device
 * setup).  Without one, try virtio-gpu - the only screen under
 * `-vga none` - and fall back to VGA text when it is absent or fails.
 */
bool arch_fb_init(const struct multiboot_info *mb_info)
{
    if (multiboot_has_framebuffer(mb_info))
        return multiboot_fb_init(mb_info);

    if (virtio_gpu_probe() == 0 && virtio_gpu_init() == 0)
        return true;

    console_puts("[--] fb: none (bootloader gave no linear framebuffer), "
                 "VGA text console\n");
    return false;
}

/*
 * A real linear framebuffer is directly visible memory: once userland
 * writes the pixels, the display already shows them.  A virtio-gpu
 * scanout is a host-side shadow, so damaged rectangles must be pushed.
 */
void arch_fb_flush(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    if (virtio_gpu_active())
        virtio_gpu_flush(x, y, w, h);
}
