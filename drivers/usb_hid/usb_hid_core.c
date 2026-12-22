// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * drivers/usb_hid/usb_hid_core.c - Portable USB HID Boot Keyboard & Mouse
 * decoder and protocol driver (MUPIX 0.8-C).
 *
 * Strictly public libc/SDK headers only — zero kernel headers, zero global
 * mutable state.
 */
#include "usb_hid_core.h"

#include <errno.h>
#include <string.h>

/* USB HID Usage Page 0x07 (Keyboard/Keypad) -> canonical MUPIX_KEY_* (evdev). */
static const uint16_t hid_usage_table[128] = {
    [0x04] = MUPIX_KEY_A,
    [0x05] = MUPIX_KEY_B,
    [0x06] = MUPIX_KEY_C,
    [0x07] = MUPIX_KEY_D,
    [0x08] = MUPIX_KEY_E,
    [0x09] = MUPIX_KEY_F,
    [0x0A] = MUPIX_KEY_G,
    [0x0B] = MUPIX_KEY_H,
    [0x0C] = MUPIX_KEY_I,
    [0x0D] = MUPIX_KEY_J,
    [0x0E] = MUPIX_KEY_K,
    [0x0F] = MUPIX_KEY_L,
    [0x10] = MUPIX_KEY_M,
    [0x11] = MUPIX_KEY_N,
    [0x12] = MUPIX_KEY_O,
    [0x13] = MUPIX_KEY_P,
    [0x14] = MUPIX_KEY_Q,
    [0x15] = MUPIX_KEY_R,
    [0x16] = MUPIX_KEY_S,
    [0x17] = MUPIX_KEY_T,
    [0x18] = MUPIX_KEY_U,
    [0x19] = MUPIX_KEY_V,
    [0x1A] = MUPIX_KEY_W,
    [0x1B] = MUPIX_KEY_X,
    [0x1C] = MUPIX_KEY_Y,
    [0x1D] = MUPIX_KEY_Z,
    [0x1E] = MUPIX_KEY_1,
    [0x1F] = MUPIX_KEY_2,
    [0x20] = MUPIX_KEY_3,
    [0x21] = MUPIX_KEY_4,
    [0x22] = MUPIX_KEY_5,
    [0x23] = MUPIX_KEY_6,
    [0x24] = MUPIX_KEY_7,
    [0x25] = MUPIX_KEY_8,
    [0x26] = MUPIX_KEY_9,
    [0x27] = MUPIX_KEY_0,
    [0x28] = MUPIX_KEY_ENTER,
    [0x29] = MUPIX_KEY_ESC,
    [0x2A] = MUPIX_KEY_BACKSPACE,
    [0x2B] = MUPIX_KEY_TAB,
    [0x2C] = MUPIX_KEY_SPACE,
    [0x2D] = MUPIX_KEY_MINUS,
    [0x2E] = MUPIX_KEY_EQUAL,
    [0x2F] = MUPIX_KEY_LEFTBRACE,
    [0x30] = MUPIX_KEY_RIGHTBRACE,
    [0x31] = MUPIX_KEY_BACKSLASH,
    [0x32] = MUPIX_KEY_BACKSLASH, /* Non-US # / ~ */
    [0x33] = MUPIX_KEY_SEMICOLON,
    [0x34] = MUPIX_KEY_APOSTROPHE,
    [0x35] = MUPIX_KEY_GRAVE,
    [0x36] = MUPIX_KEY_COMMA,
    [0x37] = MUPIX_KEY_DOT,
    [0x38] = MUPIX_KEY_SLASH,
    [0x39] = MUPIX_KEY_CAPSLOCK,
    [0x3A] = MUPIX_KEY_F1,
    [0x3B] = MUPIX_KEY_F2,
    [0x3C] = MUPIX_KEY_F3,
    [0x3D] = MUPIX_KEY_F4,
    [0x3E] = MUPIX_KEY_F5,
    [0x3F] = MUPIX_KEY_F6,
    [0x40] = MUPIX_KEY_F7,
    [0x41] = MUPIX_KEY_F8,
    [0x42] = MUPIX_KEY_F9,
    [0x43] = MUPIX_KEY_F10,
    [0x44] = MUPIX_KEY_F11,
    [0x45] = MUPIX_KEY_F12,
    [0x49] = MUPIX_KEY_INSERT,
    [0x4A] = MUPIX_KEY_HOME,
    [0x4B] = MUPIX_KEY_PAGEUP,
    [0x4C] = MUPIX_KEY_DELETE,
    [0x4D] = MUPIX_KEY_END,
    [0x4E] = MUPIX_KEY_PAGEDOWN,
    [0x4F] = MUPIX_KEY_RIGHT,
    [0x50] = MUPIX_KEY_LEFT,
    [0x51] = MUPIX_KEY_DOWN,
    [0x52] = MUPIX_KEY_UP,
    [0x54] = MUPIX_KEY_KPSLASH,
    [0x55] = MUPIX_KEY_KPASTERISK,
    [0x56] = MUPIX_KEY_KPMINUS,
    [0x57] = MUPIX_KEY_KPPLUS,
    [0x58] = MUPIX_KEY_KPENTER,
    [0x59] = MUPIX_KEY_KP1,
    [0x5A] = MUPIX_KEY_KP2,
    [0x5B] = MUPIX_KEY_KP3,
    [0x5C] = MUPIX_KEY_KP4,
    [0x5D] = MUPIX_KEY_KP5,
    [0x5E] = MUPIX_KEY_KP6,
    [0x5F] = MUPIX_KEY_KP7,
    [0x60] = MUPIX_KEY_KP8,
    [0x61] = MUPIX_KEY_KP9,
    [0x62] = MUPIX_KEY_KP0,
    [0x63] = MUPIX_KEY_KPDOT,
    [0x64] = MUPIX_KEY_102ND, /* ISO < / > (Turkish Q) */
    [0x65] = MUPIX_KEY_COMPOSE,
};

static const uint16_t hid_mod_keycodes[8] = {
    MUPIX_KEY_LEFTCTRL,   /* bit 0 */
    MUPIX_KEY_LEFTSHIFT,  /* bit 1 */
    MUPIX_KEY_LEFTALT,    /* bit 2 */
    MUPIX_KEY_LEFTMETA,   /* bit 3 */
    MUPIX_KEY_RIGHTCTRL,  /* bit 4 */
    MUPIX_KEY_RIGHTSHIFT, /* bit 5 */
    MUPIX_KEY_RIGHTALT,   /* bit 6 (AltGr) */
    MUPIX_KEY_RIGHTMETA,  /* bit 7 */
};

static const uint16_t hid_mod_masks[8] = {
    MUPIX_MOD_LCTRL,
    MUPIX_MOD_LSHIFT,
    MUPIX_MOD_LALT,
    MUPIX_MOD_LMETA,
    MUPIX_MOD_RCTRL,
    MUPIX_MOD_RSHIFT,
    MUPIX_MOD_RALT,
    MUPIX_MOD_RMETA,
};

uint16_t usb_hid_usage_to_keycode(uint8_t usage)
{
    if (usage >= 128u)
        return 0;
    return hid_usage_table[usage];
}

static int find_intr_in_ep(const mupix_usb_dev_info_t *dev,
                           uint8_t *ep_in_out, uint16_t *mps_out)
{
    if (!dev)
        return 0;
    for (uint8_t i = 0; i < dev->num_endpoints && i < USB_DEV_MAX_ENDPOINTS; i++)
    {
        const mupix_usb_ep_info_t *ep = &dev->endpoints[i];
        if ((ep->addr & 0x80u) != 0 && (ep->attr & 0x03u) == USB_EP_TYPE_INTR)
        {
            if (ep_in_out)
                *ep_in_out = ep->addr;
            if (mps_out)
                *mps_out = ep->max_packet;
            return 1;
        }
    }
    return 0;
}

int usb_hid_is_boot_kbd(const mupix_usb_dev_info_t *dev, uint8_t *ep_in_out,
                        uint16_t *mps_out)
{
    if (!dev)
        return 0;
    if (dev->iface_class != USB_CLASS_HID ||
        dev->iface_subclass != USB_HID_SUBCLASS_BOOT ||
        dev->iface_protocol != USB_HID_PROTOCOL_KBD)
        return 0;
    return find_intr_in_ep(dev, ep_in_out, mps_out);
}

int usb_hid_is_boot_mouse(const mupix_usb_dev_info_t *dev, uint8_t *ep_in_out,
                          uint16_t *mps_out)
{
    if (!dev)
        return 0;
    if (dev->iface_class != USB_CLASS_HID ||
        dev->iface_subclass != USB_HID_SUBCLASS_BOOT ||
        dev->iface_protocol != USB_HID_PROTOCOL_MOUSE)
        return 0;
    return find_intr_in_ep(dev, ep_in_out, mps_out);
}

int usb_hid_configure_boot(const usb_hid_transport_t *tr, void *ctx,
                           uint8_t slot_id, uint8_t iface_num)
{
    if (!tr || !tr->control_xfer || slot_id == 0)
        return -EINVAL;

    /* SET_PROTOCOL(Boot = 0): mandatory for Boot Interface Subclass devices. */
    usb_setup_packet_t set_proto;
    set_proto.bmRequestType = USB_REQ_DIR_OUT | USB_REQ_TYPE_CLASS | USB_REQ_RECIP_IFACE;
    set_proto.bRequest      = USB_HID_REQ_SET_PROTOCOL;
    set_proto.wValue        = USB_HID_PROTO_BOOT;
    set_proto.wIndex        = iface_num;
    set_proto.wLength       = 0;
    const int rc = tr->control_xfer(ctx, slot_id, &set_proto, NULL, 0);
    if (rc < 0 && rc != -EPIPE)
        return rc;

    /* SET_IDLE(0): report only on state change (best-effort; STALL allowed by spec). */
    usb_setup_packet_t set_idle;
    set_idle.bmRequestType = USB_REQ_DIR_OUT | USB_REQ_TYPE_CLASS | USB_REQ_RECIP_IFACE;
    set_idle.bRequest      = USB_HID_REQ_SET_IDLE;
    set_idle.wValue        = 0;
    set_idle.wIndex        = iface_num;
    set_idle.wLength       = 0;
    (void)tr->control_xfer(ctx, slot_id, &set_idle, NULL, 0);

    return 0;
}

void usb_hid_kbd_init(usb_hid_kbd_t *kbd, uint8_t slot_id, uint8_t iface_num,
                      uint8_t ep_in, uint16_t max_packet)
{
    if (!kbd)
        return;
    memset(kbd, 0, sizeof(*kbd));
    kbd->slot_id = slot_id;
    kbd->iface_num = iface_num;
    kbd->ep_in = ep_in;
    kbd->max_packet = max_packet ? max_packet : 8u;
}

void usb_hid_mouse_init(usb_hid_mouse_t *mouse, uint8_t slot_id,
                        uint8_t iface_num, uint8_t ep_in, uint16_t max_packet)
{
    if (!mouse)
        return;
    memset(mouse, 0, sizeof(*mouse));
    mouse->slot_id = slot_id;
    mouse->iface_num = iface_num;
    mouse->ep_in = ep_in;
    mouse->max_packet = max_packet ? max_packet : 4u;
}

static void emit_ev(mupix_input_event_t *out, size_t max_out, size_t *count,
                    uint32_t *seq, uint16_t type, uint16_t code,
                    uint16_t mods, int32_t value)
{
    if (!out || *count >= max_out)
        return;
    mupix_input_event_t *e = &out[(*count)++];
    memset(e, 0, sizeof(*e));
    e->seq       = ++(*seq);
    e->device_id = MUPIX_INPUT_DEV_USB;
    e->type      = type;
    e->code      = code;
    e->modifiers = mods;
    e->value     = value;
}

static int usage_in_list(const uint8_t list[6], uint8_t usage)
{
    if (usage == 0)
        return 0;
    for (int i = 0; i < 6; i++)
    {
        if (list[i] == usage)
            return 1;
    }
    return 0;
}

int usb_hid_kbd_process_report(usb_hid_kbd_t *kbd, const uint8_t *report,
                               size_t len, mupix_input_event_t *out,
                               size_t max_out)
{
    if (!kbd || !report || len < 8u)
        return -EINVAL;

    const uint8_t cur_mods = report[0];
    const uint8_t *cur_keys = report + 2u;

    /* Ignore ErrorRollOver / phantom report (HID 1.11 Appendix B.1). */
    for (int i = 0; i < 6; i++)
    {
        if (cur_keys[i] == USB_HID_USAGE_ROLLOVER)
            return 0;
    }

    size_t count = 0;
    kbd->reports_ok++;

    /* 1. Process modifier byte transitions first so key presses carry updated mods. */
    const uint8_t mod_diff = (uint8_t)(cur_mods ^ kbd->prev_mods);
    for (int bit = 0; bit < 8; bit++)
    {
        if (!(mod_diff & (1u << bit)))
            continue;
        const int pressed = (cur_mods & (1u << bit)) != 0;
        if (pressed)
            kbd->mod_state |= hid_mod_masks[bit];
        else
            kbd->mod_state &= (uint16_t)~hid_mod_masks[bit];
        emit_ev(out, max_out, &count, &kbd->seq, MUPIX_EV_KEY,
                hid_mod_keycodes[bit], kbd->mod_state,
                pressed ? MUPIX_KEY_PRESS : MUPIX_KEY_RELEASE);
    }

    /* 2. Key releases (present in prev_keys, absent in cur_keys). */
    for (int i = 0; i < 6; i++)
    {
        const uint8_t u = kbd->prev_keys[i];
        if (u == 0 || usage_in_list(cur_keys, u))
            continue;
        const uint16_t kc = usb_hid_usage_to_keycode(u);
        if (kc != 0)
        {
            emit_ev(out, max_out, &count, &kbd->seq, MUPIX_EV_KEY,
                    kc, kbd->mod_state, MUPIX_KEY_RELEASE);
        }
    }

    /* 3. Key presses (present in cur_keys, absent in prev_keys). */
    for (int i = 0; i < 6; i++)
    {
        const uint8_t u = cur_keys[i];
        if (u == 0 || usage_in_list(kbd->prev_keys, u))
            continue;
        const uint16_t kc = usb_hid_usage_to_keycode(u);
        if (kc == MUPIX_KEY_CAPSLOCK)
            kbd->mod_state ^= MUPIX_MOD_CAPS;
        if (kc != 0)
        {
            emit_ev(out, max_out, &count, &kbd->seq, MUPIX_EV_KEY,
                    kc, kbd->mod_state, MUPIX_KEY_PRESS);
        }
    }

    kbd->prev_mods = cur_mods;
    memcpy(kbd->prev_keys, cur_keys, 6u);
    return (int)count;
}

int usb_hid_mouse_process_report(usb_hid_mouse_t *mouse, const uint8_t *report,
                                 size_t len, mupix_input_event_t *out,
                                 size_t max_out)
{
    if (!mouse || !report || len < 3u)
        return -EINVAL;

    static const uint16_t btn_codes[3] = {
        MUPIX_BTN_LEFT,
        MUPIX_BTN_RIGHT,
        MUPIX_BTN_MIDDLE,
    };

    const uint8_t btns = report[0] & 0x07u;
    const int8_t dx = (int8_t)report[1];
    const int8_t dy = (int8_t)report[2];
    const int8_t wheel = (len >= 4u) ? (int8_t)report[3] : 0;

    size_t count = 0;
    mouse->reports_ok++;

    const uint8_t diff = (uint8_t)(btns ^ mouse->prev_buttons);
    for (int b = 0; b < 3; b++)
    {
        if (!(diff & (1u << b)))
            continue;
        const int pressed = (btns & (1u << b)) != 0;
        emit_ev(out, max_out, &count, &mouse->seq, MUPIX_EV_KEY,
                btn_codes[b], 0, pressed ? MUPIX_KEY_PRESS : MUPIX_KEY_RELEASE);
    }

    if (dx != 0)
        emit_ev(out, max_out, &count, &mouse->seq, MUPIX_EV_REL,
                MUPIX_REL_X, 0, (int32_t)dx);
    if (dy != 0)
        emit_ev(out, max_out, &count, &mouse->seq, MUPIX_EV_REL,
                MUPIX_REL_Y, 0, (int32_t)dy);
    if (wheel != 0)
        emit_ev(out, max_out, &count, &mouse->seq, MUPIX_EV_REL,
                MUPIX_REL_WHEEL, 0, (int32_t)wheel);

    if (count > 0)
        emit_ev(out, max_out, &count, &mouse->seq, MUPIX_EV_SYN, 0, 0, 0);

    mouse->prev_buttons = btns;
    return (int)count;
}

int usb_hid_kbd_poll(usb_hid_kbd_t *kbd, const usb_hid_transport_t *tr,
                     void *ctx, uint16_t poll_ms,
                     mupix_input_event_t *out, size_t max_out)
{
    if (!kbd || !tr || !tr->intr_in)
        return -EINVAL;

    uint8_t buf[16];
    uint32_t req_len = kbd->max_packet;
    if (req_len < 8u)
        req_len = 8u;
    if (req_len > sizeof(buf))
        req_len = sizeof(buf);

    const int n = tr->intr_in(ctx, kbd->slot_id, kbd->ep_in, buf, req_len, poll_ms);
    if (n == -EAGAIN)
        return 0;
    if (n == -EPIPE && tr->reset_ep)
    {
        (void)tr->reset_ep(ctx, kbd->slot_id, kbd->ep_in);
        return 0;
    }
    if (n < 0)
        return n;
    if (n < 8)
        return 0;

    return usb_hid_kbd_process_report(kbd, buf, (size_t)n, out, max_out);
}

int usb_hid_mouse_poll(usb_hid_mouse_t *mouse, const usb_hid_transport_t *tr,
                       void *ctx, uint16_t poll_ms,
                       mupix_input_event_t *out, size_t max_out)
{
    if (!mouse || !tr || !tr->intr_in)
        return -EINVAL;

    uint8_t buf[16];
    uint32_t req_len = mouse->max_packet;
    if (req_len < 3u)
        req_len = 3u;
    if (req_len > sizeof(buf))
        req_len = sizeof(buf);

    const int n = tr->intr_in(ctx, mouse->slot_id, mouse->ep_in, buf, req_len, poll_ms);
    if (n == -EAGAIN)
        return 0;
    if (n == -EPIPE && tr->reset_ep)
    {
        (void)tr->reset_ep(ctx, mouse->slot_id, mouse->ep_in);
        return 0;
    }
    if (n < 0)
        return n;
    if (n < 3)
        return 0;

    return usb_hid_mouse_process_report(mouse, buf, (size_t)n, out, max_out);
}
