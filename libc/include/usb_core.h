// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef USB_CORE_H
#define USB_CORE_H

#include <stddef.h>
#include <stdint.h>
#include <usb_ipc.h>

/*
 * Portable USB Core definitions, descriptor parsers, and IPC v2 client API
 * (MUPIX 0.8-B).
 *
 * Pure descriptor/setup helpers compile identically inside userspace drivers
 * (drivers/xhci, future usb_hid / usb_msc), CLI tools (lsusb), and host unit
 * tests with zero kernel dependencies.
 */

/* Standard USB Request Types (bmRequestType). */
#define USB_REQ_DIR_OUT       0x00u
#define USB_REQ_DIR_IN        0x80u
#define USB_REQ_TYPE_STANDARD 0x00u
#define USB_REQ_TYPE_CLASS    0x20u
#define USB_REQ_TYPE_VENDOR   0x40u
#define USB_REQ_RECIP_DEVICE  0x00u
#define USB_REQ_RECIP_IFACE   0x01u
#define USB_REQ_RECIP_EP      0x02u

/* Standard USB Requests (bRequest). */
#define USB_REQ_GET_STATUS        0x00u
#define USB_REQ_CLEAR_FEATURE     0x01u
#define USB_REQ_SET_FEATURE       0x03u
#define USB_REQ_SET_ADDRESS       0x05u
#define USB_REQ_GET_DESCRIPTOR    0x06u
#define USB_REQ_GET_CONFIGURATION 0x08u
#define USB_REQ_SET_CONFIGURATION 0x09u
#define USB_REQ_SET_INTERFACE     0x0Bu

/* Standard Descriptor Types. */
#define USB_DESC_DEVICE    0x01u
#define USB_DESC_CONFIG    0x02u
#define USB_DESC_STRING    0x03u
#define USB_DESC_INTERFACE 0x04u
#define USB_DESC_ENDPOINT  0x05u
#define USB_DESC_HID       0x21u
#define USB_DESC_SS_EP_COMP 0x30u

/* Standard Feature Selectors. */
#define USB_FEAT_ENDPOINT_HALT 0x00u

/* 8-byte USB Control Setup Packet (USB 2.0 Section 9.3). */
typedef struct usb_setup_packet
{
    uint8_t  bmRequestType;
    uint8_t  bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
} __attribute__((packed)) usb_setup_packet_t;

_Static_assert(sizeof(usb_setup_packet_t) == 8, "usb_setup_packet_t must be 8 bytes");

/* 18-byte USB Device Descriptor. */
typedef struct usb_device_desc
{
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint16_t bcdUSB;
    uint8_t  bDeviceClass;
    uint8_t  bDeviceSubClass;
    uint8_t  bDeviceProtocol;
    uint8_t  bMaxPacketSize0;
    uint16_t idVendor;
    uint16_t idProduct;
    uint16_t bcdDevice;
    uint8_t  iManufacturer;
    uint8_t  iProduct;
    uint8_t  iSerialNumber;
    uint8_t  bNumConfigurations;
} __attribute__((packed)) usb_device_desc_t;

_Static_assert(sizeof(usb_device_desc_t) == 18, "usb_device_desc_t must be 18 bytes");

/* 9-byte USB Configuration Descriptor header. */
typedef struct usb_config_desc
{
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint16_t wTotalLength;
    uint8_t  bNumInterfaces;
    uint8_t  bConfigurationValue;
    uint8_t  iConfiguration;
    uint8_t  bmAttributes;
    uint8_t  bMaxPower;
} __attribute__((packed)) usb_config_desc_t;

_Static_assert(sizeof(usb_config_desc_t) == 9, "usb_config_desc_t must be 9 bytes");

/* 9-byte USB Interface Descriptor. */
typedef struct usb_interface_desc
{
    uint8_t bLength;
    uint8_t bDescriptorType;
    uint8_t bInterfaceNumber;
    uint8_t bAlternateSetting;
    uint8_t bNumEndpoints;
    uint8_t bInterfaceClass;
    uint8_t bInterfaceSubClass;
    uint8_t bInterfaceProtocol;
    uint8_t iInterface;
} __attribute__((packed)) usb_interface_desc_t;

_Static_assert(sizeof(usb_interface_desc_t) == 9, "usb_interface_desc_t must be 9 bytes");

/* 7-byte USB Endpoint Descriptor. */
typedef struct usb_endpoint_desc
{
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint8_t  bEndpointAddress;
    uint8_t  bmAttributes;
    uint16_t wMaxPacketSize;
    uint8_t  bInterval;
} __attribute__((packed)) usb_endpoint_desc_t;

_Static_assert(sizeof(usb_endpoint_desc_t) == 7, "usb_endpoint_desc_t must be 7 bytes");

/* Pack / unpack an 8-byte setup packet to/from a little-endian uint64_t. */
static inline uint64_t usb_setup_to_u64(const usb_setup_packet_t *s)
{
    return (uint64_t)s->bmRequestType |
           ((uint64_t)s->bRequest << 8) |
           ((uint64_t)s->wValue << 16) |
           ((uint64_t)s->wIndex << 32) |
           ((uint64_t)s->wLength << 48);
}

static inline void usb_u64_to_setup(uint64_t v, usb_setup_packet_t *out)
{
    out->bmRequestType = (uint8_t)(v & 0xFFu);
    out->bRequest      = (uint8_t)((v >> 8) & 0xFFu);
    out->wValue        = (uint16_t)((v >> 16) & 0xFFFFu);
    out->wIndex        = (uint16_t)((v >> 32) & 0xFFFFu);
    out->wLength       = (uint16_t)((v >> 48) & 0xFFFFu);
}

/* Convert a USB endpoint address (0x01..0x0F OUT, 0x81..0x8F IN) to xHCI DCI (2..31). */
static inline uint8_t usb_ep_to_dci(uint8_t ep_addr)
{
    const uint8_t num = ep_addr & 0x0Fu;
    if (num == 0)
        return 1u; /* EP0 bidirectional */
    return (uint8_t)((num << 1) + ((ep_addr & 0x80u) ? 1u : 0u));
}

/* Pure USB descriptor helpers (host-tested). */
int usb_parse_config_desc(const uint8_t *buf, size_t len,
                          mupix_usb_dev_info_t *dev);
void usb_utf16le_to_ascii(const uint8_t *desc, size_t desc_len,
                          char *out, size_t out_cap);
const char *usb_speed_name(uint32_t speed);
const char *usb_class_name(uint8_t cls, uint8_t sub, uint8_t proto);

/* ------------------------------------------------------------------ */
/* IPC v2 USB host-controller client API (for lsusb & class drivers)   */
/* ------------------------------------------------------------------ */

typedef struct usb_client
{
    int      ep;
    int      shm_fd;
    void    *shm_buf;
    size_t   shm_size;
    uint32_t dev_id;
    uint32_t dev_gen;
    uint32_t owner_gen;
    uint16_t max_ports;
    uint16_t max_slots;
    uint16_t hci_version;
    uint16_t ctx_size;
    uint32_t attached_count;
} usb_client_t;

int usb_client_open(usb_client_t *c, const char *svc_name);
void usb_client_close(usb_client_t *c);
int usb_client_list_devs(usb_client_t *c, mupix_usb_dev_info_t *out,
                         uint32_t max_devs);
int usb_client_rescan(usb_client_t *c);
int usb_client_control_xfer(usb_client_t *c, uint8_t slot_id,
                            const usb_setup_packet_t *setup,
                            void *data, uint32_t len);
int usb_client_ep_xfer(usb_client_t *c, uint8_t slot_id, uint8_t ep_addr,
                       void *data, uint32_t len);
int usb_client_ep_xfer_poll(usb_client_t *c, uint8_t slot_id, uint8_t ep_addr,
                            void *data, uint32_t len, uint16_t poll_ms_hint);
int usb_client_reset_ep(usb_client_t *c, uint8_t slot_id, uint8_t ep_addr);

#endif /* USB_CORE_H */
