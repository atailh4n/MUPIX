// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_KEYMAP_H
#define KERNEL_KEYMAP_H

#include <stdint.h>

/*
 * Linux evdev event -> MUPIX console input bytes.
 *
 * The virtio-input device transports evdev events (the same struct as the
 * Linux input layer): type, code and a signed-ish value.  The console only
 * consumes bytes, so this maps the subset MUPIX understands:
 *
 *   EV_KEY, value 1 (press)  ->  one character, or an ESC [ X sequence
 *                               for the arrow keys so the shell's line
 *                               editor can do history and cursor moves.
 *   everything else         ->  no bytes (releases, auto-repeat values,
 *                               EV_SYN, EV_MSC, ... are ignored).
 *
 * The layout is US and deliberately simple: shift tracking is not part of
 * this task, so letters are lowercase and only the unshifted punctuation
 * is produced.  The mapping is a pure function, host-tested by
 * tests/test_input.c.
 */

/* Event types from Linux input-event-codes.h (only the ones we look at). */
#define INPUT_EV_SYN 0
#define INPUT_EV_KEY 1

/* Longest sequence one key produces: the three bytes of ESC [ X. */
#define INPUT_KEY_MAX 3

/*
 * input_event_to_bytes - Translate one evdev event
 *
 * @type/@code/@value: the event as received from the device.
 * @out: receives up to INPUT_KEY_MAX bytes.
 *
 * Returns the number of bytes written to @out (0 when the event produces
 * no console input: a release, an unmapped key, a non-key event).
 */
int input_event_to_bytes(uint16_t type, uint16_t code, uint32_t value,
                         uint8_t out[INPUT_KEY_MAX]);

/*
 * Emergency kernel console fallback translator with modifier support
 * (MUPIX_MOD_SHIFT / MUPIX_MOD_CTRL / MUPIX_MOD_CAPS).  Full selectable
 * keyboard layouts live in userspace (libc/src/keymap.c).
 */
int input_event_to_bytes_mod(uint16_t type, uint16_t code, uint32_t value,
                             uint16_t modifiers, uint8_t out[INPUT_KEY_MAX]);

#endif /* KERNEL_KEYMAP_H */
