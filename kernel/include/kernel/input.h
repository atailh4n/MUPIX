// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_INPUT_H
#define KERNEL_INPUT_H

#include <stddef.h>
#include <stdint.h>

/*
 * MUPIX Unified Input Event Subsystem (MUPIX 0.7-G).
 *
 * Every input backend (x86 PS/2 i8042, riscv64 virtio-input, future USB HID)
 * normalizes hardware events into the exact same 32-byte mupix_input_event_t
 * using canonical Linux evdev key/axis codes (input-event-codes.h).
 *
 * Keyboard layout translation belongs in userspace (libc/src/keymap.c +
 * consrv/kbdctl).  The kernel keeps only a minimal US fallback for early boot
 * or emergency console reads when no userspace input reader is active.
 */

/* Event types (Linux evdev compatible). */
#define MUPIX_EV_SYN 0u
#define MUPIX_EV_KEY 1u
#define MUPIX_EV_REL 2u
#define MUPIX_EV_ABS 3u

/* Input source IDs. */
#define MUPIX_INPUT_DEV_UNKNOWN 0u
#define MUPIX_INPUT_DEV_PS2     1u
#define MUPIX_INPUT_DEV_VIRTIO  2u
#define MUPIX_INPUT_DEV_USB     3u

/* Key press values. */
#define MUPIX_KEY_RELEASE 0
#define MUPIX_KEY_PRESS   1
#define MUPIX_KEY_REPEAT  2

/* Live modifier bitmask snapshot carried in every event. */
#define MUPIX_MOD_LSHIFT (1u << 0)
#define MUPIX_MOD_RSHIFT (1u << 1)
#define MUPIX_MOD_LCTRL  (1u << 2)
#define MUPIX_MOD_RCTRL  (1u << 3)
#define MUPIX_MOD_LALT   (1u << 4)
#define MUPIX_MOD_RALT   (1u << 5) /* AltGr */
#define MUPIX_MOD_CAPS   (1u << 6)
#define MUPIX_MOD_LMETA  (1u << 7)
#define MUPIX_MOD_RMETA  (1u << 8)

#define MUPIX_MOD_SHIFT  (MUPIX_MOD_LSHIFT | MUPIX_MOD_RSHIFT)
#define MUPIX_MOD_CTRL   (MUPIX_MOD_LCTRL  | MUPIX_MOD_RCTRL)
#define MUPIX_MOD_ALT    (MUPIX_MOD_LALT)
#define MUPIX_MOD_ALTGR  (MUPIX_MOD_RALT)

/* Canonical keycodes (Linux input-event-codes.h subset). */
#define MUPIX_KEY_ESC        1u
#define MUPIX_KEY_1          2u
#define MUPIX_KEY_2          3u
#define MUPIX_KEY_3          4u
#define MUPIX_KEY_4          5u
#define MUPIX_KEY_5          6u
#define MUPIX_KEY_6          7u
#define MUPIX_KEY_7          8u
#define MUPIX_KEY_8          9u
#define MUPIX_KEY_9          10u
#define MUPIX_KEY_0          11u
#define MUPIX_KEY_MINUS      12u
#define MUPIX_KEY_EQUAL      13u
#define MUPIX_KEY_BACKSPACE  14u
#define MUPIX_KEY_TAB        15u
#define MUPIX_KEY_Q          16u
#define MUPIX_KEY_W          17u
#define MUPIX_KEY_E          18u
#define MUPIX_KEY_R          19u
#define MUPIX_KEY_T          20u
#define MUPIX_KEY_Y          21u
#define MUPIX_KEY_U          22u
#define MUPIX_KEY_I          23u
#define MUPIX_KEY_O          24u
#define MUPIX_KEY_P          25u
#define MUPIX_KEY_LEFTBRACE  26u
#define MUPIX_KEY_RIGHTBRACE 27u
#define MUPIX_KEY_ENTER      28u
#define MUPIX_KEY_LEFTCTRL   29u
#define MUPIX_KEY_A          30u
#define MUPIX_KEY_S          31u
#define MUPIX_KEY_D          32u
#define MUPIX_KEY_F          33u
#define MUPIX_KEY_G          34u
#define MUPIX_KEY_H          35u
#define MUPIX_KEY_J          36u
#define MUPIX_KEY_K          37u
#define MUPIX_KEY_L          38u
#define MUPIX_KEY_SEMICOLON  39u
#define MUPIX_KEY_APOSTROPHE 40u
#define MUPIX_KEY_GRAVE      41u
#define MUPIX_KEY_LEFTSHIFT  42u
#define MUPIX_KEY_BACKSLASH  43u
#define MUPIX_KEY_Z          44u
#define MUPIX_KEY_X          45u
#define MUPIX_KEY_C          46u
#define MUPIX_KEY_V          47u
#define MUPIX_KEY_B          48u
#define MUPIX_KEY_N          49u
#define MUPIX_KEY_M          50u
#define MUPIX_KEY_COMMA      51u
#define MUPIX_KEY_DOT        52u
#define MUPIX_KEY_SLASH      53u
#define MUPIX_KEY_RIGHTSHIFT 54u
#define MUPIX_KEY_KPASTERISK 55u
#define MUPIX_KEY_LEFTALT    56u
#define MUPIX_KEY_SPACE      57u
#define MUPIX_KEY_CAPSLOCK   58u
#define MUPIX_KEY_F1         59u
#define MUPIX_KEY_F2         60u
#define MUPIX_KEY_F3         61u
#define MUPIX_KEY_F4         62u
#define MUPIX_KEY_F5         63u
#define MUPIX_KEY_F6         64u
#define MUPIX_KEY_F7         65u
#define MUPIX_KEY_F8         66u
#define MUPIX_KEY_F9         67u
#define MUPIX_KEY_F10        68u
#define MUPIX_KEY_KP7        71u
#define MUPIX_KEY_KP8        72u
#define MUPIX_KEY_KP9        73u
#define MUPIX_KEY_KPMINUS    74u
#define MUPIX_KEY_KP4        75u
#define MUPIX_KEY_KP5        76u
#define MUPIX_KEY_KP6        77u
#define MUPIX_KEY_KPPLUS     78u
#define MUPIX_KEY_KP1        79u
#define MUPIX_KEY_KP2        80u
#define MUPIX_KEY_KP3        81u
#define MUPIX_KEY_KP0        82u
#define MUPIX_KEY_KPDOT      83u
#define MUPIX_KEY_102ND      86u
#define MUPIX_KEY_F11        87u
#define MUPIX_KEY_F12        88u
#define MUPIX_KEY_KPENTER    96u
#define MUPIX_KEY_RIGHTCTRL  97u
#define MUPIX_KEY_KPSLASH    98u
#define MUPIX_KEY_RIGHTALT   100u
#define MUPIX_KEY_HOME       102u
#define MUPIX_KEY_UP         103u
#define MUPIX_KEY_PAGEUP     104u
#define MUPIX_KEY_LEFT       105u
#define MUPIX_KEY_RIGHT      106u
#define MUPIX_KEY_END        107u
#define MUPIX_KEY_DOWN       108u
#define MUPIX_KEY_PAGEDOWN   109u
#define MUPIX_KEY_INSERT     110u
#define MUPIX_KEY_DELETE     111u
#define MUPIX_KEY_LEFTMETA   125u
#define MUPIX_KEY_RIGHTMETA  126u
#define MUPIX_KEY_COMPOSE    127u

/* Pointer / mouse button and relative axis codes. */
#define MUPIX_BTN_LEFT   0x110u
#define MUPIX_BTN_RIGHT  0x111u
#define MUPIX_BTN_MIDDLE 0x112u
#define MUPIX_REL_X      0x00u
#define MUPIX_REL_Y      0x01u
#define MUPIX_REL_WHEEL  0x08u

#define MUPIX_INPUT_WAIT_INFINITE 0xFFFFFFFFu
#define MUPIX_INPUT_RING_CAP      128u

/*
 * Cross-architecture 32-byte unified input event (shared ABI with libc/include/input.h).
 */
typedef struct mupix_input_event
{
    uint64_t timestamp_ns; /* 0..7:   monotonic timestamp (ns) */
    uint32_t seq;          /* 8..11:  monotonic event sequence number */
    uint16_t device_id;    /* 12..13: MUPIX_INPUT_DEV_* */
    uint16_t type;         /* 14..15: MUPIX_EV_* */
    uint16_t code;         /* 16..17: canonical MUPIX_KEY_* / REL_* / BTN_* */
    uint16_t modifiers;    /* 18..19: live MUPIX_MOD_* bitmask */
    int32_t  value;        /* 20..23: 0=release, 1=press, 2=repeat, or delta */
    uint32_t flags;        /* 24..27: reserved event flags */
    uint32_t reserved;     /* 28..31 */
} mupix_input_event_t;

_Static_assert(sizeof(mupix_input_event_t) == 32,
               "mupix_input_event_t ABI size must be 32 bytes");

/* Stateful PS/2 Scancode Set 1 -> canonical evdev keycode decoder. */
typedef struct ps2_scancode_decoder
{
    uint8_t e0_prefix;
    uint8_t e1_skip;
} ps2_scancode_decoder_t;

void ps2_decoder_reset(ps2_scancode_decoder_t *dec);

/*
 * Feed one Set-1 scancode byte into @dec.
 * Returns 1 when a complete key event was decoded into *@out_code / *@out_value
 * (MUPIX_KEY_PRESS or MUPIX_KEY_RELEASE), or 0 when more prefix bytes are
 * needed / the scancode is unmapped.
 */
int ps2_decoder_feed(ps2_scancode_decoder_t *dec, uint8_t scancode,
                     uint16_t *out_code, int32_t *out_value);

/* Reset unified kernel input subsystem state (used on boot and host tests). */
void input_reset(void);

/* Register an optional poll callback (e.g. polled virtio-input on riscv64). */
typedef void (*input_poll_fn_t)(void);
void input_register_poll(input_poll_fn_t fn);

/* Push a normalized event from any hardware backend (IRQ-safe). */
void input_push_event(uint16_t device_id, uint16_t type, uint16_t code,
                      int32_t value);

/* Decode one PS/2 Set-1 byte and push the canonical event (IRQ-safe). */
void input_feed_ps2_scancode(uint16_t device_id, uint8_t scancode);

/*
 * Read up to @max unified input events into @out (syscall 107).
 * @timeout_ms: 0 = non-blocking (-EAGAIN if empty),
 *              MUPIX_INPUT_WAIT_INFINITE = block until >= 1 event,
 *              otherwise block up to @timeout_ms ms (-ETIMEDOUT if none).
 * Returns count >= 1, or negative errno.
 */
int input_read_events(mupix_input_event_t *out, uint32_t max,
                      uint32_t timeout_ms);

/*
 * Early-boot / emergency console byte fallback.
 * Returns 0 immediately whenever a userspace input reader is active so
 * userspace layout translation owns all key events without double consumption.
 */
char input_console_getc(void);

/* Query current modifier bitmask (diagnostic / tests). */
uint16_t input_get_modifiers(void);

#endif /* KERNEL_INPUT_H */
