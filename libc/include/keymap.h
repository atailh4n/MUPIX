// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef _MUPIX_KEYMAP_H
#define _MUPIX_KEYMAP_H

#include <stddef.h>
#include <stdint.h>

#include <input.h>

/*
 * MUPIX Userspace Keyboard Layout Engine (MUPIX 0.7-G).
 *
 * Translates canonical mupix_input_event_t key events (identical across PS/2,
 * VirtIO-Input, and USB HID) into UTF-8 characters or ANSI escape sequences
 * according to a runtime-selectable userspace layout:
 *   - "us"  : US QWERTY
 *   - "trq" : Turkish Q (UTF-8 + AltGr + Turkish i/İ & ı/I CapsLock rules)
 *   - "de"  : German QWERTZ (UTF-8 + AltGr)
 */

#define MUPIX_KEYMAP_OUT_MAX 8u

#define MUPIX_LAYOUT_US  0u
#define MUPIX_LAYOUT_TRQ 1u
#define MUPIX_LAYOUT_DE  2u

typedef struct mupix_keymap_state
{
    uint32_t layout_id;
    uint16_t modifiers;
} mupix_keymap_state_t;

/* Initialize state with @layout_name ("us", "trq", "de"). Returns 0 or -1. */
int mupix_keymap_init(mupix_keymap_state_t *st, const char *layout_name);

/* Switch active layout at runtime without resetting held modifier state. */
int mupix_keymap_set_layout(mupix_keymap_state_t *st, const char *layout_name);

/* Active layout name ("us", "trq", "de"). */
const char *mupix_keymap_get_layout(const mupix_keymap_state_t *st);

/* Space-separated list of supported layout names. */
const char *mupix_keymap_available_layouts(void);

/*
 * Translate one canonical mupix_input_event_t into 0..MUPIX_KEYMAP_OUT_MAX
 * UTF-8 / ANSI bytes.  Tracks Shift/Ctrl/Alt/AltGr/CapsLock internally across
 * press and release events.
 */
int mupix_keymap_translate(mupix_keymap_state_t *st,
                           const mupix_input_event_t *ev,
                           uint8_t out[MUPIX_KEYMAP_OUT_MAX]);

#endif /* _MUPIX_KEYMAP_H */
