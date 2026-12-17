// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/keymap.h>

/*
 * Linux evdev keycode -> US-layout console byte.
 *
 * Indexed by KEY_* (input-event-codes.h).  Entries that are modifiers or
 * have no console representation stay 0 and are dropped.  Shift is not
 * tracked: the unshifted character is always produced.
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

int input_event_to_bytes(uint16_t type, uint16_t code, uint32_t value,
                         uint8_t out[INPUT_KEY_MAX])
{
    /* Only a key press produces input; releases (value 0) and repeats
     * (value 2) are ignored. */
    if (type != INPUT_EV_KEY || value != 1)
        return 0;

    /* Arrow keys are ESC [ A/B/C/D so the shell's line editor can move
     * the cursor and browse history; each byte is consumed separately. */
    switch (code)
    {
    case 103: /* KEY_UP */
        out[0] = 0x1b;
        out[1] = '[';
        out[2] = 'A';
        return 3;
    case 108: /* KEY_DOWN */
        out[0] = 0x1b;
        out[1] = '[';
        out[2] = 'B';
        return 3;
    case 106: /* KEY_RIGHT */
        out[0] = 0x1b;
        out[1] = '[';
        out[2] = 'C';
        return 3;
    case 105: /* KEY_LEFT */
        out[0] = 0x1b;
        out[1] = '[';
        out[2] = 'D';
        return 3;
    default:
        break;
    }

    if (code < sizeof(us_layout))
    {
        out[0] = us_layout[code];
        return out[0] != 0 ? 1 : 0;
    }
    return 0;
}
