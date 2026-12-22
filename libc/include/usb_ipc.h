// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef USB_IPC_H
#define USB_IPC_H

#include <stdint.h>

/*
 * IPC v2 modular USB host-controller protocol (MUPIX 0.8-B, usb.v2).
 *
 * Published per xHCI/USB host controller instance at /services/usb.<dev_name>
 * (e.g. /services/usb.pci-00.14.0).  Used by lsusb and class drivers (0.8-C
 * USB HID, USB Mass Storage) to enumerate attached USB devices and execute
 * Control, Bulk, and Interrupt transfers without touching hardware MMIO.
 */

#define USB_V2_IPC_PROTO    0x55534232u /* "USB2" */
#define USB_V2_SVC_PREFIX   "usb."

/* Operations (low 32 bits of req.words[0]). */
#define USB_V2_OP_CTRL_INFO    1u
#define USB_V2_OP_LIST_DEVS    2u
#define USB_V2_OP_RESCAN       3u
#define USB_V2_OP_CONTROL_XFER 4u
#define USB_V2_OP_EP_XFER      5u
#define USB_V2_OP_RESET_EP     6u

/* USB link speeds (match xHCI Port Speed IDs). */
#define USB_SPEED_UNKNOWN 0u
#define USB_SPEED_FULL    1u /* 12 Mbps (USB 1.1 / 2.0 FS) */
#define USB_SPEED_LOW     2u /* 1.5 Mbps (USB 1.1 LS) */
#define USB_SPEED_HIGH    3u /* 480 Mbps (USB 2.0 HS) */
#define USB_SPEED_SUPER   4u /* 5 Gbps (USB 3.0 SS) */
#define USB_SPEED_SUPERP  5u /* 10 Gbps (USB 3.1 SSP) */

/* Endpoint transfer types (bmAttributes & 0x03). */
#define USB_EP_TYPE_CONTROL 0u
#define USB_EP_TYPE_ISOCH   1u
#define USB_EP_TYPE_BULK    2u
#define USB_EP_TYPE_INTR    3u

/* Standard USB class codes. */
#define USB_CLASS_PER_IFACE 0x00u
#define USB_CLASS_AUDIO     0x01u
#define USB_CLASS_CDC       0x02u
#define USB_CLASS_HID       0x03u
#define USB_CLASS_MASS_STOR 0x08u
#define USB_CLASS_HUB       0x09u
#define USB_CLASS_VENDOR    0xFFu

/* Transfer cap per IPC request (matches xHCI bounce DMA buffer). */
#define USB_IPC_MAX_BYTES 16384u

/* Maximum endpoints embedded per enumerated USB device record. */
#define USB_DEV_MAX_ENDPOINTS 8u
#define USB_DEV_STR_MAX       48u

/* Device flags in mupix_usb_dev_info_t::flags. */
#define USB_DEV_FLAG_CONFIGURED (1u << 0)
#define USB_DEV_FLAG_HUB        (1u << 1)

/*
 * Cross-architecture 8-byte USB endpoint descriptor snapshot.
 */
typedef struct mupix_usb_ep_info
{
    uint8_t  addr;       /* bEndpointAddress (bit 7 = IN, bits 3:0 = ep num) */
    uint8_t  attr;       /* bmAttributes (bits 1:0 = USB_EP_TYPE_*) */
    uint16_t max_packet; /* wMaxPacketSize (masked to bits 10:0) */
    uint8_t  interval;   /* bInterval */
    uint8_t  dci;        /* xHCI Device Context Index (2..31) */
    uint16_t reserved;
} mupix_usb_ep_info_t;

_Static_assert(sizeof(mupix_usb_ep_info_t) == 8,
               "mupix_usb_ep_info_t ABI size must be 8 bytes");

/*
 * Cross-architecture 192-byte enumerated USB device snapshot.
 * Zero implicit padding on i386, amd64, and riscv64.
 */
typedef struct mupix_usb_dev_info
{
    uint32_t slot_id;        /* 0..3:   xHCI slot id (1..255) */
    uint32_t port;           /* 4..7:   1-based root hub port number */
    uint32_t speed;          /* 8..11:  USB_SPEED_* */
    uint16_t vendor_id;      /* 12..13: idVendor */
    uint16_t product_id;     /* 14..15: idProduct */
    uint16_t bcd_device;     /* 16..17: bcdDevice */
    uint8_t  dev_class;      /* 18:     bDeviceClass */
    uint8_t  dev_subclass;   /* 19:     bDeviceSubClass */
    uint8_t  dev_protocol;   /* 20:     bDeviceProtocol */
    uint8_t  max_packet0;    /* 21:     EP0 max packet size code/bytes */
    uint8_t  config_value;   /* 22:     active bConfigurationValue */
    uint8_t  num_interfaces; /* 23:     bNumInterfaces in active config */
    uint8_t  iface_class;    /* 24:     primary interface bInterfaceClass */
    uint8_t  iface_subclass; /* 25:     primary interface bInterfaceSubClass */
    uint8_t  iface_protocol; /* 26:     primary interface bInterfaceProtocol */
    uint8_t  iface_number;   /* 27:     primary interface bInterfaceNumber */
    uint8_t  num_endpoints;  /* 28:     valid entries in endpoints[] */
    uint8_t  flags;          /* 29:     USB_DEV_FLAG_* */
    uint16_t reserved;       /* 30..31 */
    mupix_usb_ep_info_t endpoints[USB_DEV_MAX_ENDPOINTS]; /* 32..95 */
    char     manufacturer[USB_DEV_STR_MAX];               /* 96..143 */
    char     product[USB_DEV_STR_MAX];                    /* 144..191 */
} mupix_usb_dev_info_t;

_Static_assert(sizeof(mupix_usb_dev_info_t) == 192,
               "mupix_usb_dev_info_t ABI size must be 192 bytes");

/* Packing helpers for req.words[0] and CTRL_INFO replies. */
static inline uint64_t usb_v2_pack_req0(uint32_t op, uint8_t slot_id,
                                        uint8_t ep_addr, uint16_t aux)
{
    return (uint64_t)op |
           ((uint64_t)slot_id << 32) |
           ((uint64_t)ep_addr << 40) |
           ((uint64_t)aux << 48);
}

static inline uint32_t usb_v2_req_op(uint64_t w0)
{
    return (uint32_t)(w0 & 0xFFFFFFFFu);
}

static inline uint8_t usb_v2_req_slot(uint64_t w0)
{
    return (uint8_t)((w0 >> 32) & 0xFFu);
}

static inline uint8_t usb_v2_req_ep(uint64_t w0)
{
    return (uint8_t)((w0 >> 40) & 0xFFu);
}

static inline uint16_t usb_v2_req_aux(uint64_t w0)
{
    return (uint16_t)((w0 >> 48) & 0xFFFFu);
}

static inline uint64_t usb_v2_pack_identity(uint32_t dev_id, uint32_t dev_gen,
                                            uint32_t owner_gen)
{
    return ((uint64_t)(dev_id & 0xFFFFu)) |
           ((uint64_t)(dev_gen & 0xFFFFu) << 16) |
           ((uint64_t)owner_gen << 32);
}

#endif /* USB_IPC_H */
