// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/fb.h>
#include <arch/mmio.h>
#include <arch/multiboot2.h>
#include <arch/vga.h>
#include <arch/virtio_gpu.h>
#include <kernel/console.h>
#include <kernel/virtio_gpu.h>

static void default_color_layout(uint32_t bpp, struct fb_info *fb)
{
    switch (bpp)
    {
    case 32:
    case 24:
        fb->red_pos = 16; fb->red_mask = 8;
        fb->green_pos = 8; fb->green_mask = 8;
        fb->blue_pos = 0; fb->blue_mask = 8;
        break;
    case 16:
        fb->red_pos = 11; fb->red_mask = 5;
        fb->green_pos = 5; fb->green_mask = 6;
        fb->blue_pos = 0; fb->blue_mask = 5;
        break;
    default:
        break;
    }
}

static bool color_layout_sane(const struct fb_info *fb)
{
    struct { uint8_t pos, mask; } ch[3] = {
        { fb->red_pos, fb->red_mask },
        { fb->green_pos, fb->green_mask },
        { fb->blue_pos, fb->blue_mask },
    };

    for (int i = 0; i < 3; i++)
    {
        if (ch[i].mask == 0 || ch[i].mask > 8)
            return false;
        if ((uint32_t)ch[i].pos + ch[i].mask > fb->bpp)
            return false;
        for (int j = i + 1; j < 3; j++)
        {
            if (ch[i].pos < ch[j].pos + ch[j].mask &&
                ch[j].pos < ch[i].pos + ch[i].mask)
                return false;
        }
    }
    return true;
}

static bool mb2_fb_init(const mb2_parsed_t *mb2)
{
    struct fb_info fb;

    fb.addr = 0;
    fb.phys = (phys_addr_t)mb2->fb_addr;
    fb.width = mb2->fb_width;
    fb.height = mb2->fb_height;
    fb.pitch = mb2->fb_pitch;
    fb.bpp = mb2->fb_bpp;
    fb.red_pos = mb2->fb_red_pos;
    fb.red_mask = mb2->fb_red_mask;
    fb.green_pos = mb2->fb_green_pos;
    fb.green_mask = mb2->fb_green_mask;
    fb.blue_pos = mb2->fb_blue_pos;
    fb.blue_mask = mb2->fb_blue_mask;

    if (fb.bpp != 16 && fb.bpp != 24 && fb.bpp != 32)
        return false;

    if (!color_layout_sane(&fb))
        default_color_layout(fb.bpp, &fb);

    const uint64_t span = (uint64_t)fb.pitch * fb.height;
    if (span == 0 || span > MMIO_WINDOW_SIZE)
        return false;

    void *mapped = mmio_map(fb.phys, (size_t)span, "framebuffer");
    if (!mapped)
        return false;

    fb.addr = (uintptr_t)mapped;
    if (!fb_init(&fb))
        return false;

    vga_enable(0);
    return true;
}

bool arch_fb_init(const mb2_parsed_t *mb2)
{
    if (mb2 && mb2->has_fb && mb2_fb_init(mb2))
        return true;

    if (virtio_gpu_probe() == 0 && virtio_gpu_init() == 0)
    {
        vga_enable(0);
        return true;
    }

    return false;
}

void arch_fb_flush(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    if (virtio_gpu_active())
        virtio_gpu_flush(x, y, w, h);
}
