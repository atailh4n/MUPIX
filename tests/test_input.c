// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * Host test: Linux evdev keycode -> console byte mapping (kernel/input/keymap.c).
 *
 * The pure mapping is compiled on the host: US-layout letters, digits and
 * punctuation, the control keys, the multi-byte arrow sequences, an
 * unknown keycode, and the events that must produce nothing (releases and
 * non-key events).
 */
#include <kernel/keymap.h>

#include <stdio.h>

static int failures;

#define CHECK(desc, cond)                                                      \
    do                                                                         \
    {                                                                          \
        if (cond)                                                              \
            printf("  ok   %s\n", desc);                                        \
        else                                                                   \
        {                                                                      \
            printf("  FAIL %s\n", desc);                                        \
            failures++;                                                        \
        }                                                                      \
    } while (0)

/* A single-byte key press. */
static int key_is(uint16_t code, uint8_t expected)
{
    uint8_t out[INPUT_KEY_MAX];

    return input_event_to_bytes(INPUT_EV_KEY, code, 1, out) == 1 &&
           out[0] == expected;
}

/* A multi-byte key press: exactly @len bytes matching @expected. */
static int seq_is(uint16_t code, const uint8_t *expected, int len)
{
    uint8_t out[INPUT_KEY_MAX];

    if (input_event_to_bytes(INPUT_EV_KEY, code, 1, out) != len)
        return 0;
    for (int i = 0; i < len; i++)
        if (out[i] != expected[i])
            return 0;
    return 1;
}

int main(void)
{
    uint8_t out[INPUT_KEY_MAX];
    static const uint8_t up[] = { 0x1b, '[', 'A' };
    static const uint8_t down[] = { 0x1b, '[', 'B' };
    static const uint8_t right[] = { 0x1b, '[', 'C' };
    static const uint8_t left[] = { 0x1b, '[', 'D' };

    printf("input keymap:\n");

    /* ---- letters (lowercase, no shift tracking) ---- */
    CHECK("KEY_A -> 'a'", key_is(30, 'a'));
    CHECK("KEY_M -> 'm'", key_is(50, 'm'));
    CHECK("KEY_Z -> 'z'", key_is(44, 'z'));

    /* ---- digits ---- */
    CHECK("KEY_1 -> '1'", key_is(2, '1'));
    CHECK("KEY_0 -> '0'", key_is(11, '0'));
    CHECK("KEY_KP5 -> '5'", key_is(76, '5'));

    /* ---- punctuation ---- */
    CHECK("KEY_MINUS -> '-'", key_is(12, '-'));
    CHECK("KEY_SEMICOLON -> ';'", key_is(39, ';'));
    CHECK("KEY_SLASH -> '/'", key_is(53, '/'));

    /* ---- control keys ---- */
    CHECK("KEY_ENTER -> '\\n'", key_is(28, '\n'));
    CHECK("KEY_BACKSPACE -> 0x7f", key_is(14, 0x7f));
    CHECK("KEY_TAB -> '\\t'", key_is(15, '\t'));
    CHECK("KEY_SPACE -> ' '", key_is(57, ' '));
    CHECK("KEY_ESC -> 0x1b", key_is(1, 0x1b));

    /* ---- arrows: ESC [ A/B/C/D as separate bytes ---- */
    CHECK("KEY_UP -> ESC [ A", seq_is(103, up, 3));
    CHECK("KEY_DOWN -> ESC [ B", seq_is(108, down, 3));
    CHECK("KEY_RIGHT -> ESC [ C", seq_is(106, right, 3));
    CHECK("KEY_LEFT -> ESC [ D", seq_is(105, left, 3));

    /* ---- nothing: unknown keycode, modifiers, releases, other types ---- */
    CHECK("unknown keycode 200 -> nothing",
          input_event_to_bytes(INPUT_EV_KEY, 200, 1, out) == 0);
    CHECK("modifier KEY_LEFTSHIFT -> nothing",
          input_event_to_bytes(INPUT_EV_KEY, 42, 1, out) == 0);
    CHECK("release (value 0) of KEY_A is ignored",
          input_event_to_bytes(INPUT_EV_KEY, 30, 0, out) == 0);
    CHECK("release (value 0) of KEY_UP is ignored",
          input_event_to_bytes(INPUT_EV_KEY, 103, 0, out) == 0);
    CHECK("EV_SYN is ignored",
          input_event_to_bytes(INPUT_EV_SYN, 0, 0, out) == 0);
    CHECK("non-key event type is ignored",
          input_event_to_bytes(2, 8, 1, out) == 0); /* EV_REL, REL_X */

    if (failures)
    {
        printf("input keymap: %d FAILED\n", failures);
        return 1;
    }
    printf("input keymap: all passed\n");
    return 0;
}
