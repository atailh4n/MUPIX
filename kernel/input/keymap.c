// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/keymap.h>
#include <kernel/input.h>

/*
 * Linux evdev keycode -> US-layout console byte (minimal kernel fallback).
 *
 * Full selectable keyboard layouts (us, trq, de, ...) live in userspace
 * (libc/src/keymap.c).  This fallback only serves early boot / emergency
 * console reads when no userspace input consumer is attached.
 */
static const uint8_t us_layout[128] = {
    [1] = 0x1b,  /* KEY_ESC */
    [2] = '1', [3] = '2', [4] = '3', [5] = '4', [6] = '5',
    [7] = '6', [8] = '7', [9] = '8', [10] = '9', [11] = '0',
    [12] = '-', [13] = '=',
    [14] = 0x7f, /* KEY_BACKSPACE */
    [15] = '\t', /* KEY_TAB */
    [16] = 'q', [17] = 'w', [18] = 'e', [19] = 'r', [20] = 't',
    [21] = 'y', [22] = 'u', [23] = 'i', [24] = 'o', [25] = 'p',
    [26] = '[', [27] = ']',
    [28] = '\n', /* KEY_ENTER */
    [30] = 'a', [31] = 's', [32] = 'd', [33] = 'f', [34] = 'g',
    [35] = 'h', [36] = 'j', [37] = 'k', [38] = 'l',
    [39] = ';', [40] = '\'', [41] = '`',
    [43] = '\\',
    [44] = 'z', [45] = 'x', [46] = 'c', [47] = 'v', [48] = 'b',
    [49] = 'n', [50] = 'm',
    [51] = ',', [52] = '.', [53] = '/',
    [55] = '*',  /* KEY_KPASTERISK */
    [57] = ' ',  /* KEY_SPACE */
    [71] = '7', [72] = '8', [73] = '9', [74] = '-',
    [75] = '4', [76] = '5', [77] = '6', [78] = '+',
    [79] = '1', [80] = '2', [81] = '3', [82] = '0', [83] = '.',
    [96] = '\n', /* KEY_KPENTER */
    [98] = '/',  /* KEY_KPSLASH */
};

static const uint8_t us_layout_shift[128] = {
    [1] = 0x1b,
    [2] = '!', [3] = '@', [4] = '#', [5] = '$', [6] = '%',
    [7] = '^', [8] = '&', [9] = '*', [10] = '(', [11] = ')',
    [12] = '_', [13] = '+',
    [14] = 0x7f,
    [15] = '\t',
    [16] = 'Q', [17] = 'W', [18] = 'E', [19] = 'R', [20] = 'T',
    [21] = 'Y', [22] = 'U', [23] = 'I', [24] = 'O', [25] = 'P',
    [26] = '{', [27] = '}',
    [28] = '\n',
    [30] = 'A', [31] = 'S', [32] = 'D', [33] = 'F', [34] = 'G',
    [35] = 'H', [36] = 'J', [37] = 'K', [38] = 'L',
    [39] = ':', [40] = '"', [41] = '~',
    [43] = '|',
    [44] = 'Z', [45] = 'X', [46] = 'C', [47] = 'V', [48] = 'B',
    [49] = 'N', [50] = 'M',
    [51] = '<', [52] = '>', [53] = '?',
    [55] = '*',
    [57] = ' ',
    [96] = '\n',
    [98] = '/',
};

int input_event_to_bytes_mod(uint16_t type, uint16_t code, uint32_t value,
                             uint16_t modifiers, uint8_t out[INPUT_KEY_MAX])
{
    if (type != INPUT_EV_KEY || value != 1)
        return 0;

    switch (code)
    {
    case 103: out[0] = 0x1b; out[1] = '['; out[2] = 'A'; return 3;
    case 108: out[0] = 0x1b; out[1] = '['; out[2] = 'B'; return 3;
    case 106: out[0] = 0x1b; out[1] = '['; out[2] = 'C'; return 3;
    case 105: out[0] = 0x1b; out[1] = '['; out[2] = 'D'; return 3;
    default: break;
    }

    if (code >= sizeof(us_layout))
        return 0;

    const int shift = (modifiers & MUPIX_MOD_SHIFT) != 0;
    const int caps = (modifiers & MUPIX_MOD_CAPS) != 0;
    const int ctrl = (modifiers & MUPIX_MOD_CTRL) != 0;
    uint8_t ch = shift ? us_layout_shift[code] : us_layout[code];
    if (ch == 0)
        return 0;

    if (caps && ch >= 'a' && ch <= 'z')
        ch = (uint8_t)(ch - 32);
    else if (caps && ch >= 'A' && ch <= 'Z')
        ch = (uint8_t)(ch + 32);

    if (ctrl && ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')))
    {
        uint8_t lower = (ch >= 'A' && ch <= 'Z') ? (uint8_t)(ch + 32) : ch;
        ch = (uint8_t)(lower - 'a' + 1);
    }

    out[0] = ch;
    return 1;
}

int input_event_to_bytes(uint16_t type, uint16_t code, uint32_t value,
                         uint8_t out[INPUT_KEY_MAX])
{
    return input_event_to_bytes_mod(type, code, value, 0, out);
}
