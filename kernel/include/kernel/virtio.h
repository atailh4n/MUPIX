/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_VIRTIO_H
#define KERNEL_VIRTIO_H

#include <stdint.h>

/*
 * Transport-independent virtio definitions and split-virtqueue helpers.
 *
 * The device status handshake, feature bits and device ids are the same
 * for every transport (virtio-mmio on riscv64, virtio-pci on both
 * architectures), and the split virtqueue layout is shared by all of
 * their drivers.  A transport header (arch/<arch>/include/arch/virtio.h
 * for virtio-mmio, kernel/virtio_pci.h for virtio-pci) builds on this.
 *
 * The helpers are pure C plus __atomic fences, so the host test suite can
 * compile them.
 */

/* Device status bits. */
#define VIRTIO_STATUS_ACKNOWLEDGE        1u
#define VIRTIO_STATUS_DRIVER             2u
#define VIRTIO_STATUS_DRIVER_OK          4u
#define VIRTIO_STATUS_FEATURES_OK        8u
#define VIRTIO_STATUS_DEVICE_NEEDS_RESET 64u
#define VIRTIO_STATUS_FAILED             128u

/* Feature bits.  Bit 32 (VERSION_1) lives in the high feature word. */
#define VIRTIO_F_VERSION_1 32u

/* Device ids (virtio spec, 4.1.2 "Device ID"). */
#define VIRTIO_ID_NET   1u
#define VIRTIO_ID_BLOCK 2u
#define VIRTIO_ID_GPU   16u
#define VIRTIO_ID_INPUT 18u

/* Descriptor flags. */
#define VIRTQ_DESC_F_NEXT  1u
#define VIRTQ_DESC_F_WRITE 2u

/* Split virtqueue descriptor (16 bytes, must be 16-byte aligned). */
typedef struct virtio_desc
{
    uint64_t addr;   /* guest-physical address of the buffer */
    uint32_t len;    /* buffer length in bytes */
    uint16_t flags;  /* VIRTQ_DESC_F_* */
    uint16_t next;   /* next descriptor index when F_NEXT is set */
} virtio_desc_t;

/* Entry of the used ring (8 bytes, 4-byte aligned). */
typedef struct virtio_used_elem
{
    uint32_t id;   /* head descriptor index */
    uint32_t len;  /* bytes written into the driver's buffers */
} virtio_used_elem_t;

/*
 * One split virtqueue.  The three rings live in separate PMM frames: the
 * descriptor table needs 16-byte alignment, the available ring 2, the used
 * ring 4; page-aligned frames satisfy all three with room to spare.
 * Legacy virtio-mmio puts all three in one contiguous page-aligned region
 * addressed by QueuePFN (see arch/riscv64/drivers/virtio_mmio.c).
 */
typedef struct virtio_queue
{
    uint16_t size;                   /* number of descriptors */
    uint16_t index;                  /* queue index the device knows it by */
    uint16_t notify_off;             /* PCI: queue_notify_off * multiplier */
    virtio_desc_t *desc;             /* descriptor table */
    volatile uint16_t *avail_flags;
    volatile uint16_t *avail_idx;
    volatile uint16_t *avail_ring;
    volatile uint16_t *used_flags;
    volatile uint16_t *used_idx;
    volatile virtio_used_elem_t *used_ring;
    uint16_t last_used;              /* driver's view of used->idx */

    uint64_t desc_pa;
    uint64_t avail_pa;
    uint64_t used_pa;
} virtio_queue_t;

/*
 * Full memory fence separating normal-memory ring updates from the
 * device's view of them (and vice versa).  The C11 seq_cst fence lowers to
 * `fence rw, rw` on riscv64 and to mfence (or an equivalent locked
 * operation) on i386: the conservative form the virtio publish/observe
 * points require, without an assembly file per architecture.
 */
static inline void virtio_fence(void)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

/*
 * Publish descriptor-chain head @head on the available ring: the ring
 * entry must be visible before the index that advertises it, and the
 * index before the notification the caller sends afterwards.
 */
static inline void virtio_queue_add_avail(virtio_queue_t *q, uint16_t head)
{
    uint16_t idx = *q->avail_idx;

    q->avail_ring[idx % q->size] = head;
    virtio_fence();
    *q->avail_idx = (uint16_t)(idx + 1);
    virtio_fence();
}

/*
 * Pop one used entry if the device published one.  Returns 1 with
 * *id_out / *len_out filled (the read fence runs after the index change
 * is observed), 0 when there is nothing new.
 */
static inline int virtio_queue_pop_used(virtio_queue_t *q, uint32_t *id_out,
                                        uint32_t *len_out)
{
    if (*q->used_idx == q->last_used)
        return 0;

    virtio_fence();
    virtio_used_elem_t elem = q->used_ring[q->last_used % q->size];
    q->last_used++;

    if (id_out)
        *id_out = elem.id;
    if (len_out)
        *len_out = elem.len;
    return 1;
}

#endif /* KERNEL_VIRTIO_H */
