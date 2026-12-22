// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef MUPIX_DRV_XHCI_CORE_H
#define MUPIX_DRV_XHCI_CORE_H

/*
 * drivers/xhci/xhci_core.h - Portable, per-instance xHCI 1.1/1.2 host
 * controller driver built strictly on the public MUPIX Driver SDK
 * (<mupix_driver.h>) and USB Core (<usb_core.h>).
 *
 * Zero kernel headers, zero global mutable state, zero 64-bit divisions.
 * Supports 32-byte and 64-byte contexts (CSZ), BIOS/UEFI USBLEGSUP handoff,
 * Scratchpad Buffers, MSI/INTx + polling event completion, Control/Bulk/
 * Interrupt transfers, root-hub hotplug rescan, and strict DMA quarantine.
 */

#include <mupix_driver.h>
#include <usb_core.h>
#include <stddef.h>
#include <stdint.h>

/* Capability Register Offsets (from BAR0). */
#define XHCI_CAP_CAPLENGTH   0x00u /* uint8_t caplen, uint16_t hciversion at +2 */
#define XHCI_CAP_HCSPARAMS1  0x04u
#define XHCI_CAP_HCSPARAMS2  0x08u
#define XHCI_CAP_HCSPARAMS3  0x0Cu
#define XHCI_CAP_HCCPARAMS1  0x10u
#define XHCI_CAP_DBOFF       0x14u
#define XHCI_CAP_RTSOFF      0x18u

/* Operational Register Offsets (from op_base = CAPLENGTH). */
#define XHCI_OP_USBCMD       0x00u
#define XHCI_OP_USBSTS       0x04u
#define XHCI_OP_PAGESIZE     0x08u
#define XHCI_OP_DNCTRL       0x14u
#define XHCI_OP_CRCR         0x18u /* 64-bit */
#define XHCI_OP_DCBAAP       0x30u /* 64-bit */
#define XHCI_OP_CONFIG       0x38u
#define XHCI_OP_PORTSC_BASE  0x400u
#define XHCI_OP_PORT_STRIDE  0x10u

/* USBCMD bits. */
#define XHCI_CMD_RS          (1u << 0)
#define XHCI_CMD_HCRST       (1u << 1)
#define XHCI_CMD_INTE        (1u << 2)
#define XHCI_CMD_HSEE        (1u << 3)

/* USBSTS bits. */
#define XHCI_STS_HCH         (1u << 0)
#define XHCI_STS_HSE         (1u << 2)
#define XHCI_STS_EINT        (1u << 3)
#define XHCI_STS_PCD         (1u << 4)
#define XHCI_STS_CNR         (1u << 11)
#define XHCI_STS_HCE         (1u << 12)

/* PORTSC bits. */
#define XHCI_PORTSC_CCS      (1u << 0)
#define XHCI_PORTSC_PED      (1u << 1)
#define XHCI_PORTSC_PR       (1u << 4)
#define XHCI_PORTSC_PP       (1u << 9)
#define XHCI_PORTSC_CSC      (1u << 17)
#define XHCI_PORTSC_PEC      (1u << 18)
#define XHCI_PORTSC_WRC      (1u << 19)
#define XHCI_PORTSC_OCC      (1u << 20)
#define XHCI_PORTSC_PRC      (1u << 21)
#define XHCI_PORTSC_PLC      (1u << 22)
#define XHCI_PORTSC_CEC      (1u << 23)
#define XHCI_PORTSC_CHANGE_MASK \
    (XHCI_PORTSC_CSC | XHCI_PORTSC_PEC | XHCI_PORTSC_WRC | \
     XHCI_PORTSC_OCC | XHCI_PORTSC_PRC | XHCI_PORTSC_PLC | XHCI_PORTSC_CEC)
#define XHCI_PORTSC_PRESERVE 0x0E00C3E0u

/* Interrupter 0 Register Offsets (from rts_off + 0x20). */
#define XHCI_IR0_OFF         0x20u
#define XHCI_IR_IMAN         0x00u
#define XHCI_IR_IMOD         0x04u
#define XHCI_IR_ERSTSZ       0x08u
#define XHCI_IR_ERSTBA       0x10u /* 64-bit */
#define XHCI_IR_ERDP         0x18u /* 64-bit */
#define XHCI_IMAN_IP         (1u << 0)
#define XHCI_IMAN_IE         (1u << 1)
#define XHCI_ERDP_EHB        (1ULL << 3)

/* Extended Capability IDs (xECP). */
#define XHCI_XECP_LEGSUP     1u
#define XHCI_XECP_PROTOCOL   2u
#define XHCI_LEGSUP_BIOS     (1u << 16)
#define XHCI_LEGSUP_OS       (1u << 24)

/* TRB Types (bits 15:10 of trb.control). */
#define XHCI_TRB_NORMAL           1u
#define XHCI_TRB_SETUP            2u
#define XHCI_TRB_DATA             3u
#define XHCI_TRB_STATUS           4u
#define XHCI_TRB_LINK             6u
#define XHCI_TRB_ENABLE_SLOT      9u
#define XHCI_TRB_DISABLE_SLOT     10u
#define XHCI_TRB_ADDRESS_DEVICE   11u
#define XHCI_TRB_CONFIG_ENDPOINT  12u
#define XHCI_TRB_EVAL_CONTEXT     13u
#define XHCI_TRB_RESET_ENDPOINT   14u
#define XHCI_TRB_STOP_ENDPOINT    15u
#define XHCI_TRB_SET_TR_DEQUEUE   16u
#define XHCI_TRB_NOOP_CMD         23u
#define XHCI_TRB_TRANSFER_EVENT   32u
#define XHCI_TRB_CMD_COMPLETION   33u
#define XHCI_TRB_PORT_STATUS_CHG  34u

/* TRB Control bits. */
#define XHCI_TRB_CYCLE            (1u << 0)
#define XHCI_TRB_TC               (1u << 1)  /* Toggle Cycle (Link TRB) */
#define XHCI_TRB_ISP              (1u << 2)  /* Interrupt on Short Packet */
#define XHCI_TRB_IOC              (1u << 5)  /* Interrupt on Completion */
#define XHCI_TRB_IDT              (1u << 6)  /* Immediate Data */
#define XHCI_TRB_DIR_IN           (1u << 16) /* Data/Status stage direction IN */
#define XHCI_TRB_TRT_NONE         (0u << 16)
#define XHCI_TRB_TRT_OUT          (2u << 16)
#define XHCI_TRB_TRT_IN           (3u << 16)

/* TRB Completion Codes (bits 31:24 of event.status). */
#define XHCI_COMP_SUCCESS         1u
#define XHCI_COMP_DATA_BUF_ERR    2u
#define XHCI_COMP_BABBLE          3u
#define XHCI_COMP_USB_XACT_ERR    4u
#define XHCI_COMP_TRB_ERR         5u
#define XHCI_COMP_STALL           6u
#define XHCI_COMP_SHORT_PACKET    13u

/* Endpoint Type codes in xHCI Endpoint Context dw1[5:3]. */
#define XHCI_EP_ISOCH_OUT         1u
#define XHCI_EP_BULK_OUT          2u
#define XHCI_EP_INTR_OUT          3u
#define XHCI_EP_CONTROL           4u
#define XHCI_EP_ISOCH_IN          5u
#define XHCI_EP_BULK_IN           6u
#define XHCI_EP_INTR_IN           7u

/* Driver limits (sized comfortably under 2 MiB device DMA quota). */
#define XHCI_PAGE_SIZE            4096u
#define XHCI_RING_TRBS            256u /* 256 * 16B = 4 KiB (255 usable + 1 Link) */
#define XHCI_MAX_SLOTS            16u
#define XHCI_MAX_SCRATCHPADS      64u
#define XHCI_MAX_DCI              32u  /* DCI 1..31 */
#define XHCI_BOUNCE_BYTES         USB_IPC_MAX_BYTES /* 16 KiB */

/* 16-byte xHCI Transfer Request Block (TRB). */
typedef struct xhci_trb
{
    uint64_t param;
    uint32_t status;
    uint32_t control;
} xhci_trb_t;

_Static_assert(sizeof(xhci_trb_t) == 16, "xhci_trb_t must be 16 bytes");

/* 16-byte Event Ring Segment Table Entry (ERSTE). */
typedef struct xhci_erste
{
    uint64_t ring_base;
    uint32_t ring_size;
    uint32_t reserved;
} xhci_erste_t;

_Static_assert(sizeof(xhci_erste_t) == 16, "xhci_erste_t must be 16 bytes");

typedef struct xhci_ring
{
    xhci_trb_t         *trbs;
    uint64_t            phys;
    uint16_t            enqueue;
    uint8_t             cycle;
    uint8_t             active;
    mupix_drv_dma_buf_t dma;
} xhci_ring_t;

typedef struct xhci_slot
{
    uint8_t              in_use;
    uint8_t              slot_id;
    uint8_t              port;
    uint8_t              speed;
    mupix_drv_dma_buf_t  dev_ctx_dma;
    xhci_ring_t          ep_rings[XHCI_MAX_DCI]; /* indexed by DCI 1..31 */
    mupix_usb_dev_info_t info;
} xhci_slot_t;

typedef struct xhci_dev
{
    mupix_drv_ctx_t    *sdk;

    /* Decoded capability geometry. */
    uint8_t             cap_len;
    uint16_t            hci_version;
    uint32_t            op_base;
    uint32_t            rt_base;
    uint32_t            db_base;
    uint32_t            max_slots;
    uint32_t            max_ports;
    uint32_t            max_scratchpads;
    uint32_t            ctx_size; /* 32 or 64 bytes per context */
    uint8_t             use_irq;
    uint8_t             legsup_handoff_done;

    /* Core controller DMA rings & tables. */
    mupix_drv_dma_buf_t dcbaa_dma;
    mupix_drv_dma_buf_t erst_dma;
    mupix_drv_dma_buf_t ev_ring_dma;
    mupix_drv_dma_buf_t in_ctx_dma;
    mupix_drv_dma_buf_t bounce_dma;
    mupix_drv_dma_buf_t scratch_arr_dma;
    mupix_drv_dma_buf_t scratch_pages_dma; /* single contiguous allocation */

    xhci_ring_t         cmd_ring;
    volatile xhci_trb_t *ev_ring;
    uint16_t            ev_dequeue;
    uint8_t             ev_cycle;

    /* Active USB slots (1-indexed by slot_id in 1..XHCI_MAX_SLOTS). */
    xhci_slot_t         slots[XHCI_MAX_SLOTS + 1u];
    uint32_t            attached_count;
    uint8_t             port_change_pending;

    /* Lifecycle & safety tracking. */
    uint8_t             initialized;
    uint8_t             dma_programmed;
    uint8_t             dma_quiesced_ok;
    uint8_t             faulted;

    /* Diagnostics counters. */
    uint64_t            cmds_ok;
    uint64_t            xfers_ok;
    uint64_t            errors;
} xhci_dev_t;

/*
 * Probe BAR0 registers, perform BIOS/UEFI USBLEGSUP handoff, halt/reset the
 * controller, allocate DCBAA/rings/scratchpads, start xHCI, and enumerate all
 * attached root-hub USB devices.  Returns 0 on success or a negative errno.
 */
int xhci_init(xhci_dev_t *dev, mupix_drv_ctx_t *sdk);

/* Rescan root hub ports for hotplugged / unplugged devices. Returns active count or -errno. */
int xhci_rescan_ports(xhci_dev_t *dev);

/* Copy up to @max_devs active device snapshots into @out. Returns count or -errno. */
int xhci_list_devices(const xhci_dev_t *dev, mupix_usb_dev_info_t *out,
                      uint32_t max_devs);

/* Execute a USB Control transfer on EP0 of @slot_id. Returns bytes transferred or -errno. */
int xhci_control_xfer(xhci_dev_t *dev, uint8_t slot_id,
                      const usb_setup_packet_t *setup,
                      void *data, uint32_t len);

/* Execute a Bulk or Interrupt transfer on @ep_addr of @slot_id. Returns bytes transferred or -errno. */
int xhci_ep_xfer(xhci_dev_t *dev, uint8_t slot_id, uint8_t ep_addr,
                 void *data, uint32_t len);

/*
 * Bounded Interrupt/Bulk poll transfer: if no event completes within
 * @poll_iters, issues xHCI Stop Endpoint + Set TR Dequeue Pointer to safely
 * detach bounce DMA and returns -EAGAIN without faulting the controller.
 * Passing @poll_iters == 0 behaves identically to xhci_ep_xfer().
 */
int xhci_ep_xfer_poll(xhci_dev_t *dev, uint8_t slot_id, uint8_t ep_addr,
                      void *data, uint32_t len, uint32_t poll_iters);

/* Recover a stalled endpoint via xHCI Reset Endpoint + Set TR Dequeue Pointer. */
int xhci_reset_endpoint(xhci_dev_t *dev, uint8_t slot_id, uint8_t ep_addr);

/*
 * Safe teardown: halt + reset controller, quiesce DMA ONLY if hardware stop is
 * confirmed (else release unquiesced to quarantine), free all DMA buffers, and
 * unmap MMIO.  Idempotent.
 */
void xhci_shutdown(xhci_dev_t *dev);

#endif /* MUPIX_DRV_XHCI_CORE_H */
