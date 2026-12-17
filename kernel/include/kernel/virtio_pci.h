/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_VIRTIO_PCI_H
#define KERNEL_VIRTIO_PCI_H

#include <stdbool.h>
#include <stdint.h>

#include <kernel/pci.h>
#include <kernel/virtio.h>

/*
 * Modern virtio-pci transport (virtio 1.x), shared by i386 and riscv64.
 *
 * A virtio PCI device describes its register windows with vendor-specific
 * PCI capabilities (capability id 0x09).  Each capability names a BAR, an
 * offset inside it and a length; the cfg_type byte says which virtio
 * structure it is:
 *
 *   1 COMMON_CFG  feature negotiation, status, queue setup
 *   2 NOTIFY_CFG  queue notification (plus a 32-bit multiplier)
 *   3 ISR_CFG     interrupt status / acknowledge (one byte)
 *   4 DEVICE_CFG  device-specific configuration (optional)
 *
 * BARs are assigned by the architecture's pci_init(); this transport asks
 * the architecture to make the BARs it needs CPU-accessible (MMIO through
 * the direct map on riscv64, the uncached device window on i386; port I/O
 * on i386 for an I/O BAR) and then drives the registers through that.
 *
 * Interrupts are NOT used: the device's PCI interrupt line is recorded but
 * no architecture wires PCI interrupts yet, so requests are polled
 * (bounded, never a hang) and the ISR byte is acknowledged after every
 * completion anyway, so a stale pending bit cannot confuse a later
 * IRQ-driven driver.
 *
 * The transport is deliberately device-agnostic: virtio_pci_probe() takes
 * a virtio device id (VIRTIO_ID_*) and virtio_pci_init() only negotiates
 * features the device driver asks for.  The architecture supplies
 * arch/virtio_pci.h (BAR mapping and port access hooks); everything else
 * lives in kernel/virtio/virtio_pci.c.
 */

/* Every virtio device has this PCI vendor id. */
#define VIRTIO_PCI_VENDOR_ID 0x1af4u

/* Modern PCI device ids are 0x1040 + the virtio device id; transitional
 * (legacy-compatible) devices use the legacy numbering 0x1000 + (id - 1)
 * (0x1000 is net, 0x1001 block, ...).  Both are accepted when the modern
 * capability list is present. */
#define VIRTIO_PCI_MODERN_ID_BASE       0x1040u
#define VIRTIO_PCI_TRANSITIONAL_ID_BASE 0x1000u

/* Vendor-specific capability id and the cfg_type values it carries. */
#define VIRTIO_PCI_CAP_VENDOR     0x09u
#define VIRTIO_PCI_CAP_COMMON_CFG 1u
#define VIRTIO_PCI_CAP_NOTIFY_CFG 2u
#define VIRTIO_PCI_CAP_ISR_CFG    3u
#define VIRTIO_PCI_CAP_DEVICE_CFG 4u
#define VIRTIO_PCI_CAP_PCI_CFG    5u

/* Highest cfg_type kept from the capability list (PCI_CFG is not needed). */
#define VIRTIO_PCI_CAP_COUNT 6u

/* Common configuration structure (virtio 1.2, 4.1.4.3), byte offsets. */
#define VIRTIO_PCI_COMMON_DEVICE_FEATURE_SELECT 0x00u
#define VIRTIO_PCI_COMMON_DEVICE_FEATURE        0x04u
#define VIRTIO_PCI_COMMON_DRIVER_FEATURE_SELECT 0x08u
#define VIRTIO_PCI_COMMON_DRIVER_FEATURE        0x0cu
#define VIRTIO_PCI_COMMON_MSIX_CONFIG          0x10u
#define VIRTIO_PCI_COMMON_NUM_QUEUES           0x12u
#define VIRTIO_PCI_COMMON_DEVICE_STATUS        0x14u
#define VIRTIO_PCI_COMMON_CONFIG_GENERATION    0x15u
#define VIRTIO_PCI_COMMON_QUEUE_SELECT         0x16u
#define VIRTIO_PCI_COMMON_QUEUE_SIZE           0x18u
#define VIRTIO_PCI_COMMON_QUEUE_MSIX_VECTOR    0x1au
#define VIRTIO_PCI_COMMON_QUEUE_ENABLE         0x1cu
#define VIRTIO_PCI_COMMON_QUEUE_NOTIFY_OFF     0x1eu
#define VIRTIO_PCI_COMMON_QUEUE_DESC           0x20u
#define VIRTIO_PCI_COMMON_QUEUE_DRIVER         0x28u
#define VIRTIO_PCI_COMMON_QUEUE_DEVICE         0x30u
#define VIRTIO_PCI_COMMON_QUEUE_NOTIFY_DATA    0x38u
#define VIRTIO_PCI_COMMON_QUEUE_RESET          0x3au

/* PCI header fields this transport reads itself.  PCI_STATUS (0x06) and the
 * capability-list bit are standard; pci.h already names the register. */
#define VIRTIO_PCI_STATUS_CAP_LIST 0x10u
#define VIRTIO_PCI_CAP_PTR        0x34u
#define VIRTIO_PCI_INTERRUPT_LINE 0x3cu

/* Return codes, matching the virtio-mmio convention. */
#define VIRTIO_PCI_OK    0
#define VIRTIO_PCI_NODEV 1
#define VIRTIO_PCI_ERR (-1)

/* One CPU-accessible window of a PCI BAR: an MMIO virtual address, or an
 * x86 I/O port number when is_io is set. */
typedef struct virtio_pci_region
{
    uintptr_t base;
    uint8_t is_io;
} virtio_pci_region_t;

typedef struct virtio_pci_dev
{
    pci_device_t pci;      /* enumerated PCI function (config space access) */
    uint16_t device_id;    /* virtio device id: VIRTIO_ID_* */
    uint8_t irq_line;      /* PCI interrupt line (not used, see above) */

    /* CPU-accessible base of each capability region. */
    virtio_pci_region_t common;      /* COMMON_CFG */
    virtio_pci_region_t notify;      /* NOTIFY_CFG */
    virtio_pci_region_t isr;         /* ISR_CFG */
    virtio_pci_region_t device_cfg;  /* DEVICE_CFG, base 0 when absent */
    uint32_t notify_multiplier;

    uint16_t num_queues;
    uint16_t queue_notify_off;   /* notify offset of the queue we set up */
    uint32_t features_lo;        /* negotiated driver features, low word */
    uint32_t features_hi;        /* negotiated driver features, high word */

    /*
     * Physical base and size of the MMIO BAR holding COMMON_CFG: the
     * window a ring-3 driver would map to drive the device itself.  0 for
     * an I/O BAR (only x86 port space, no MMIO window).
     */
    uint64_t mmio_phys;
    uint64_t mmio_size;

    virtio_queue_t queue;       /* queue 0 (the driver's main queue) */
} virtio_pci_dev_t;

/*
 * virtio_pci_probe - Find a virtio device and map its capability BARs
 * @virtio_id: virtio device id to look for (e.g. VIRTIO_ID_GPU)
 * @out: transport state to fill
 *
 * Walks the enumerated PCI table, keeps the first function whose vendor id
 * is 0x1af4 and whose PCI device id decodes to @virtio_id, parses its
 * vendor-specific capability list and maps every BAR the capabilities
 * reference.
 *
 * Must run after pci_init() (config space and BAR assignment) and before
 * pmm_init() on riscv64: paging_map_mmio() may only extend the boot
 * page-table arena before the PMM reserves it (see
 * arch/riscv64/include/arch/paging.h).  On i386 the device MMIO window is
 * pre-allocated by mmio_init(), so any time after that works.
 *
 * Returns VIRTIO_PCI_OK, VIRTIO_PCI_NODEV when no such device exists, or
 * VIRTIO_PCI_ERR when the device is present but its modern capabilities are
 * missing or unusable (e.g. a pure legacy device).
 */
int virtio_pci_probe(uint16_t virtio_id, virtio_pci_dev_t *out);

/*
 * Multi-queue form of the handshake, mirroring the virtio-mmio split:
 *
 *   virtio_pci_init_begin()      reset, features, FEATURES_OK
 *   virtio_pci_setup_queue()     once per queue (rings + enable)
 *   virtio_pci_init_complete()   DRIVER_OK
 *
 * virtio_pci_init() is begin + setup_queue(0, &dev->queue) + complete.
 */
int virtio_pci_init_begin(virtio_pci_dev_t *dev, uint32_t accept_lo,
                          uint32_t accept_hi);
int virtio_pci_setup_queue(virtio_pci_dev_t *dev, uint16_t index,
                          virtio_queue_t *q);
int virtio_pci_init_complete(virtio_pci_dev_t *dev);

/* Notify the device about @q (QueueNotify value is the queue index). */
void virtio_pci_notify_queue(virtio_pci_dev_t *dev, virtio_queue_t *q);

/* Read and clear the ISR status byte. */
void virtio_pci_ack_interrupt(virtio_pci_dev_t *dev);

/* Device-specific configuration space (DEVICE_CFG), 0 when absent. */
uint8_t virtio_pci_config_read8(virtio_pci_dev_t *dev, uint32_t off);
uint16_t virtio_pci_config_read16(virtio_pci_dev_t *dev, uint32_t off);
uint32_t virtio_pci_config_read32(virtio_pci_dev_t *dev, uint32_t off);

/*
 * virtio_pci_init - Reset, negotiate features and set up queue 0
 * @dev: probed transport
 * @accept_lo/@accept_hi: feature bits the driver is willing to use.  The
 *   transport always requires VIRTIO_F_VERSION_1 and silently drops bits
 *   the device does not offer.
 *
 * Performs the full modern status handshake:
 *   reset -> ACKNOWLEDGE -> DRIVER -> feature words -> FEATURES_OK
 *   (read back) -> queue 0 (size, three rings, enable) -> DRIVER_OK.
 *
 * Requires the PMM (the queue rings are three PMM frames).  Returns
 * VIRTIO_PCI_OK or VIRTIO_PCI_ERR.
 */
int virtio_pci_init(virtio_pci_dev_t *dev, uint32_t accept_lo,
                    uint32_t accept_hi);

/* Add @head to the available ring and publish it with the fences the split
 * virtqueue requires.  The caller fills the descriptors first and calls
 * virtio_pci_notify() afterwards. */
void virtio_pci_add_avail(virtio_pci_dev_t *dev, uint16_t head);

/* Notify the device about queue 0 (queue_notify_off * multiplier). */
void virtio_pci_notify(virtio_pci_dev_t *dev);

/*
 * Poll used->idx until the device consumes the next entry (bounded by
 * @poll_limit), then read the used element and acknowledge the ISR.
 *
 * Returns 0 with *id_out / *len_out filled, or -1 on timeout.
 */
int virtio_pci_wait_used(virtio_pci_dev_t *dev, uint32_t poll_limit,
                        uint32_t *id_out, uint32_t *len_out);

#endif /* KERNEL_VIRTIO_PCI_H */
