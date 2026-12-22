// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef MUPIX_DRV_USB_HID_CORE_H
#define MUPIX_DRV_USB_HID_CORE_H

/*
 * drivers/usb_hid/usb_hid_core.h - Portable, per-instance USB HID Boot
 * Keyboard (03:01:01) & Boot Mouse (03:01:02) decoder and protocol helper
 * (MUPIX 0.8-C).
 *
 * Zero kernel headers, zero global mutable state.  Emits canonical 32-byte
 * mupix_input_event_t records identical to PS/2 Set-1 and VirtIO-Input
 * (device_id = MUPIX_INPUT_DEV_USB).
 */

#include <input.h>
#include <stddef.h>
#include <stdint.h>
#include <usb_core.h>

/* USB HID Class-Specific Request Codes (HID 1.11 Section 7.2). */
#define USB_HID_REQ_GET_REPORT   0x01u
#define USB_HID_REQ_GET_IDLE     0x02u
#define USB_HID_REQ_GET_PROTOCOL 0x03u
#define USB_HID_REQ_SET_REPORT   0x09u
#define USB_HID_REQ_SET_IDLE     0x0Au
#define USB_HID_REQ_SET_PROTOCOL 0x0Bu

#define USB_HID_PROTO_BOOT       0u
#define USB_HID_PROTO_REPORT     1u

/* USB HID Subclass / Protocol IDs. */
#define USB_HID_SUBCLASS_BOOT    0x01u
#define USB_HID_PROTOCOL_KBD     0x01u
#define USB_HID_PROTOCOL_MOUSE   0x02u

/* HID ErrorRollOver / Phantom key usage code. */
#define USB_HID_USAGE_ROLLOVER   0x01u

/* Maximum events one report transition can emit (8 mod + 6 rel + 6 press + syn). */
#define USB_HID_MAX_EVENTS       24u

typedef struct usb_hid_transport
{
    int (*control_xfer)(void *ctx, uint8_t slot_id,
                        const usb_setup_packet_t *setup,
                        void *data, uint32_t len);
    int (*intr_in)(void *ctx, uint8_t slot_id, uint8_t ep_addr,
                   void *data, uint32_t len, uint16_t poll_ms);
    int (*reset_ep)(void *ctx, uint8_t slot_id, uint8_t ep_addr);
} usb_hid_transport_t;

typedef struct usb_hid_kbd
{
    uint8_t  slot_id;
    uint8_t  iface_num;
    uint8_t  ep_in;
    uint16_t max_packet;
    uint8_t  prev_mods;
    uint8_t  prev_keys[6];
    uint16_t mod_state; /* MUPIX_MOD_* including CapsLock latch */
    uint32_t seq;
    uint64_t reports_ok;
} usb_hid_kbd_t;

typedef struct usb_hid_mouse
{
    uint8_t  slot_id;
    uint8_t  iface_num;
    uint8_t  ep_in;
    uint16_t max_packet;
    uint8_t  prev_buttons;
    uint32_t seq;
    uint64_t reports_ok;
} usb_hid_mouse_t;

/* Translate a USB HID Usage Page 0x07 code into canonical MUPIX_KEY_* (0 if unknown). */
uint16_t usb_hid_usage_to_keycode(uint8_t usage);

/* Identify HID Boot devices from a USB Core mupix_usb_dev_info_t snapshot. */
int usb_hid_is_boot_kbd(const mupix_usb_dev_info_t *dev, uint8_t *ep_in_out,
                        uint16_t *mps_out);
int usb_hid_is_boot_mouse(const mupix_usb_dev_info_t *dev, uint8_t *ep_in_out,
                          uint16_t *mps_out);

/* Issue HID SET_PROTOCOL(Boot) and SET_IDLE(0) on an interface. */
int usb_hid_configure_boot(const usb_hid_transport_t *tr, void *ctx,
                           uint8_t slot_id, uint8_t iface_num);

/* Initialize per-device keyboard / mouse decoder state. */
void usb_hid_kbd_init(usb_hid_kbd_t *kbd, uint8_t slot_id, uint8_t iface_num,
                      uint8_t ep_in, uint16_t max_packet);
void usb_hid_mouse_init(usb_hid_mouse_t *mouse, uint8_t slot_id,
                        uint8_t iface_num, uint8_t ep_in, uint16_t max_packet);

/*
 * Decode one 8-byte Boot Keyboard report into canonical mupix_input_event_t
 * transitions.  Returns number of emitted events (>= 0), ignoring phantom
 * ErrorRollOver (0x01) reports cleanly.
 */
int usb_hid_kbd_process_report(usb_hid_kbd_t *kbd, const uint8_t *report,
                               size_t len, mupix_input_event_t *out,
                               size_t max_out);

/*
 * Decode one 3- or 4-byte Boot Mouse report into canonical MUPIX_EV_KEY
 * (buttons) + MUPIX_EV_REL (X/Y/Wheel) + MUPIX_EV_SYN events.
 * Returns number of emitted events (>= 0).
 */
int usb_hid_mouse_process_report(usb_hid_mouse_t *mouse, const uint8_t *report,
                                 size_t len, mupix_input_event_t *out,
                                 size_t max_out);

/* Poll one HID report over @tr and decode into @out. Returns event count, 0 (no change), or -errno. */
int usb_hid_kbd_poll(usb_hid_kbd_t *kbd, const usb_hid_transport_t *tr,
                     void *ctx, uint16_t poll_ms,
                     mupix_input_event_t *out, size_t max_out);
int usb_hid_mouse_poll(usb_hid_mouse_t *mouse, const usb_hid_transport_t *tr,
                       void *ctx, uint16_t poll_ms,
                       mupix_input_event_t *out, size_t max_out);

#endif /* MUPIX_DRV_USB_HID_CORE_H */
