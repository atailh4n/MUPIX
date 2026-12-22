// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef MUPIX_DRV_USB_MSC_CORE_H
#define MUPIX_DRV_USB_MSC_CORE_H

/*
 * drivers/usb_msc/usb_msc_core.h - Portable, per-instance USB Mass Storage
 * Bulk-Only Transport (BBB, 08:06:50) + SCSI Block driver (MUPIX 0.8-C).
 *
 * Zero kernel headers, zero global mutable state, zero 64-bit divisions.
 */

#include <stddef.h>
#include <stdint.h>
#include <usb_core.h>

/* USB Mass Storage BBB class constants. */
#define USB_MSC_SUBCLASS_SCSI   0x06u
#define USB_MSC_PROTO_BBB       0x50u

#define USB_MSC_REQ_RESET       0xFFu /* Bulk-Only Mass Storage Reset */
#define USB_MSC_REQ_GET_MAX_LUN 0xFEu /* Get Max LUN */

#define USB_MSC_CBW_SIG         0x43425355u /* "USBC" */
#define USB_MSC_CSW_SIG         0x53425355u /* "USBS" */
#define USB_MSC_CBW_FLAG_OUT    0x00u
#define USB_MSC_CBW_FLAG_IN     0x80u

#define USB_MSC_CSW_PASS        0x00u
#define USB_MSC_CSW_FAIL        0x01u
#define USB_MSC_CSW_PHASE_ERR   0x02u

/* SCSI Command Opcodes. */
#define SCSI_OP_TEST_UNIT_READY 0x00u
#define SCSI_OP_REQUEST_SENSE   0x03u
#define SCSI_OP_INQUIRY         0x12u
#define SCSI_OP_MODE_SENSE_6    0x1Au
#define SCSI_OP_READ_CAP_10     0x25u
#define SCSI_OP_READ_10         0x28u
#define SCSI_OP_WRITE_10        0x2Au
#define SCSI_OP_SYNC_CACHE_10   0x35u
#define SCSI_OP_READ_16         0x88u
#define SCSI_OP_WRITE_16        0x8Au
#define SCSI_OP_SERVICE_ACT_IN  0x9Eu
#define SCSI_SA_READ_CAP_16     0x10u

/* SCSI Sense Keys. */
#define SCSI_SK_NO_SENSE        0x00u
#define SCSI_SK_RECOVERED       0x01u
#define SCSI_SK_NOT_READY       0x02u
#define SCSI_SK_MEDIUM_ERR      0x03u
#define SCSI_SK_HARDWARE_ERR    0x04u
#define SCSI_SK_ILLEGAL_REQ     0x05u
#define SCSI_SK_UNIT_ATTENTION  0x06u
#define SCSI_SK_DATA_PROTECT    0x07u

/* 31-byte Bulk-Only Command Block Wrapper (CBW). */
typedef struct usb_msc_cbw
{
    uint32_t signature;
    uint32_t tag;
    uint32_t data_len;
    uint8_t  flags;
    uint8_t  lun;
    uint8_t  cb_len;
    uint8_t  cb[16];
} __attribute__((packed)) usb_msc_cbw_t;

_Static_assert(sizeof(usb_msc_cbw_t) == 31, "usb_msc_cbw_t must be 31 bytes");

/* 13-byte Bulk-Only Command Status Wrapper (CSW). */
typedef struct usb_msc_csw
{
    uint32_t signature;
    uint32_t tag;
    uint32_t residue;
    uint8_t  status;
} __attribute__((packed)) usb_msc_csw_t;

_Static_assert(sizeof(usb_msc_csw_t) == 13, "usb_msc_csw_t must be 13 bytes");

typedef struct usb_msc_transport
{
    int (*control_xfer)(void *ctx, uint8_t slot_id,
                        const usb_setup_packet_t *setup,
                        void *data, uint32_t len);
    int (*bulk_xfer)(void *ctx, uint8_t slot_id, uint8_t ep_addr,
                     void *data, uint32_t len);
    int (*reset_ep)(void *ctx, uint8_t slot_id, uint8_t ep_addr);
} usb_msc_transport_t;

typedef struct usb_msc_dev
{
    const usb_msc_transport_t *tr;
    void                      *tr_ctx;

    uint8_t  slot_id;
    uint8_t  iface_num;
    uint8_t  ep_in;
    uint8_t  ep_out;
    uint8_t  lun;
    uint8_t  max_lun;
    uint32_t next_tag;

    uint64_t sector_count;
    uint32_t sector_size;
    uint8_t  lba_shift;
    uint8_t  read_only;
    uint8_t  use_16byte_rw;
    uint8_t  initialized;

    char     vendor[9];
    char     product[17];
    char     revision[5];

    uint8_t  last_sense_key;
    uint8_t  last_asc;
    uint8_t  last_ascq;

    uint64_t reads_ok;
    uint64_t writes_ok;
    uint64_t flushes_ok;
    uint64_t resets_done;
    uint64_t io_errors;
} usb_msc_dev_t;

/* Identify a USB Mass Storage BBB device and extract its Bulk IN / Bulk OUT EPs. */
int usb_msc_is_bbb_device(const mupix_usb_dev_info_t *dev,
                          uint8_t *ep_in_out, uint8_t *ep_out_out);

/* Probe and initialize LUN 0 (GET_MAX_LUN, INQUIRY, TUR+SENSE, READ CAPACITY, MODE SENSE). */
int usb_msc_init(usb_msc_dev_t *dev, const usb_msc_transport_t *tr, void *tr_ctx,
                 uint8_t slot_id, uint8_t iface_num,
                 uint8_t ep_in, uint8_t ep_out);

/* Execute a raw SCSI command over BBB with stall & phase-error recovery. */
int usb_msc_scsi_cmd(usb_msc_dev_t *dev, const uint8_t *cdb, uint8_t cdb_len,
                     int is_in, void *data, uint32_t data_len,
                     uint32_t *actual_out);

/* Block I/O operations (chunked cleanly to USB_IPC_MAX_BYTES, zero 64-bit div). */
int usb_msc_read(usb_msc_dev_t *dev, uint64_t lba, uint32_t sectors, void *dst);
int usb_msc_write(usb_msc_dev_t *dev, uint64_t lba, uint32_t sectors,
                  const void *src);
int usb_msc_flush(usb_msc_dev_t *dev);

#endif /* MUPIX_DRV_USB_MSC_CORE_H */
