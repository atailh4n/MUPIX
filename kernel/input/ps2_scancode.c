// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/input.h>

/*
 * Pure PS/2 Scancode Set 1 -> canonical Linux evdev keycode decoder (0.7-G).
 *
 * Produces the EXACT same MUPIX_KEY_* codes as virtio-input and USB HID so
 * x86 PS/2 keyboards and RISC-V virtio-input devices share one event stream
 * and one userspace layout engine.
 */

void ps2_decoder_reset(ps2_scancode_decoder_t *dec)
{
    if (!dec)
        return;
    dec->e0_prefix = 0;
    dec->e1_skip = 0;
}

static uint16_t decode_e0(uint8_t code)
{
    switch (code)
    {
    case 0x1Cu: return MUPIX_KEY_KPENTER;
    case 0x1Du: return MUPIX_KEY_RIGHTCTRL;
    case 0x35u: return MUPIX_KEY_KPSLASH;
    case 0x38u: return MUPIX_KEY_RIGHTALT;
    case 0x47u: return MUPIX_KEY_HOME;
    case 0x48u: return MUPIX_KEY_UP;
    case 0x49u: return MUPIX_KEY_PAGEUP;
    case 0x4Bu: return MUPIX_KEY_LEFT;
    case 0x4Du: return MUPIX_KEY_RIGHT;
    case 0x4Fu: return MUPIX_KEY_END;
    case 0x50u: return MUPIX_KEY_DOWN;
    case 0x51u: return MUPIX_KEY_PAGEDOWN;
    case 0x52u: return MUPIX_KEY_INSERT;
    case 0x53u: return MUPIX_KEY_DELETE;
    case 0x5Bu: return MUPIX_KEY_LEFTMETA;
    case 0x5Cu: return MUPIX_KEY_RIGHTMETA;
    case 0x5Du: return MUPIX_KEY_COMPOSE;
    default:    return 0u;
    }
}

static uint16_t decode_plain(uint8_t code)
{
    /* IBM PC Set-1 codes 0x01..0x58 align 1:1 with Linux evdev KEY_ESC..KEY_F12
     * (filtering out unused gaps 0x54, 0x55). */
    if (code >= 0x01u && code <= 0x53u)
        return (uint16_t)code;
    if (code == 0x56u)
        return MUPIX_KEY_102ND;
    if (code == 0x57u)
        return MUPIX_KEY_F11;
    if (code == 0x58u)
        return MUPIX_KEY_F12;
    return 0u;
}

int ps2_decoder_feed(ps2_scancode_decoder_t *dec, uint8_t scancode,
                     uint16_t *out_code, int32_t *out_value)
{
    if (!dec || !out_code || !out_value)
        return 0;

    if (dec->e1_skip > 0)
    {
        dec->e1_skip--;
        return 0;
    }

    if (scancode == 0xE1u)
    {
        /* Pause/Break sequence starts with 0xE1 followed by two bytes. */
        dec->e0_prefix = 0;
        dec->e1_skip = 2;
        return 0;
    }

    if (scancode == 0xE0u)
    {
        dec->e0_prefix = 1;
        return 0;
    }

    const int released = (scancode & 0x80u) != 0;
    const uint8_t raw = (uint8_t)(scancode & 0x7Fu);
    uint16_t keycode;

    if (dec->e0_prefix)
    {
        dec->e0_prefix = 0;
        /* Ignore synthetic fake-shift prefixes (E0 2A / E0 36) from PrintScreen. */
        if (raw == 0x2Au || raw == 0x36u)
            return 0;
        keycode = decode_e0(raw);
    }
    else
    {
        keycode = decode_plain(raw);
    }

    if (keycode == 0)
        return 0;

    *out_code = keycode;
    *out_value = released ? MUPIX_KEY_RELEASE : MUPIX_KEY_PRESS;
    return 1;
}
