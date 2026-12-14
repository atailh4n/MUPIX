#ifndef ARCH_VIRTIO_H
#define ARCH_VIRTIO_H

#include <stdbool.h>
#include <stdint.h>

/*
 * virtio-mmio transport (modern, version 2) on riscv64.
 *
 * The device is a memory-mapped register window (one 4 KiB page on QEMU
 * virt) reached through the direct map.  This transport is polled: no
 * interrupt is enabled, the PLIC is a later task.  InterruptStatus is
 * acknowledged after every completed request anyway, so a stale pending
 * bit cannot confuse a later IRQ-driven driver.
 *
 * Both MMIO versions are implemented: modern (version 2, QueueDesc/Driver/
 * Device + QueueReady) and legacy (version 1, GuestPageSize + QueueAlign +
 * QueuePFN).  QEMU's virt machine reports version 1 for virtio-blk-device
 * by default and version 2 with virtio-mmio.force-legacy=false, so both
 * paths are exercised.
 */

/* Register offsets from the MMIO window base. */
#define VIRTIO_MMIO_MAGIC_VALUE        0x000
#define VIRTIO_MMIO_VERSION            0x004
#define VIRTIO_MMIO_DEVICE_ID          0x008
#define VIRTIO_MMIO_VENDOR_ID         0x00c
#define VIRTIO_MMIO_DEVICE_FEATURES    0x010
#define VIRTIO_MMIO_DEVICE_FEATURES_SEL 0x014
#define VIRTIO_MMIO_DRIVER_FEATURES    0x020
#define VIRTIO_MMIO_DRIVER_FEATURES_SEL 0x024
#define VIRTIO_MMIO_GUEST_PAGE_SIZE    0x028 /* legacy only */
#define VIRTIO_MMIO_QUEUE_SEL         0x030
#define VIRTIO_MMIO_QUEUE_NUM_MAX      0x034
#define VIRTIO_MMIO_QUEUE_NUM         0x038
#define VIRTIO_MMIO_QUEUE_ALIGN       0x03c /* legacy only */
#define VIRTIO_MMIO_QUEUE_PFN         0x040 /* legacy only */
#define VIRTIO_MMIO_QUEUE_READY       0x044 /* modern only */
#define VIRTIO_MMIO_QUEUE_NOTIFY      0x050
#define VIRTIO_MMIO_INTERRUPT_STATUS  0x060
#define VIRTIO_MMIO_INTERRUPT_ACK     0x064
#define VIRTIO_MMIO_STATUS            0x070
#define VIRTIO_MMIO_QUEUE_DESC_LOW    0x080
#define VIRTIO_MMIO_QUEUE_DESC_HIGH   0x084
#define VIRTIO_MMIO_QUEUE_DRIVER_LOW  0x090
#define VIRTIO_MMIO_QUEUE_DRIVER_HIGH 0x094
#define VIRTIO_MMIO_QUEUE_DEVICE_LOW  0x0a0
#define VIRTIO_MMIO_QUEUE_DEVICE_HIGH 0x0a4
#define VIRTIO_MMIO_CONFIG_GENERATION 0x0fc
#define VIRTIO_MMIO_CONFIG           0x100

#define VIRTIO_MMIO_MAGIC 0x74726976u /* "virt" */

/* Device status bits. */
#define VIRTIO_STATUS_ACKNOWLEDGE      1u
#define VIRTIO_STATUS_DRIVER           2u
#define VIRTIO_STATUS_DRIVER_OK        4u
#define VIRTIO_STATUS_FEATURES_OK      8u
#define VIRTIO_STATUS_DEVICE_NEEDS_RESET 64u
#define VIRTIO_STATUS_FAILED           128u

/* Feature bits.  Bit 32 (VERSION_1) lives in the high feature word. */
#define VIRTIO_F_VERSION_1 32u

/* Device ids. */
#define VIRTIO_ID_NET    1u
#define VIRTIO_ID_BLOCK  2u
#define VIRTIO_ID_GPU    16u
#define VIRTIO_ID_INPUT  18u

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
 * Queue 0, split layout.  Modern (v2) rings live in separate PMM frames:
 * the descriptor table needs 16-byte alignment, the available ring 2, the
 * used ring 4; page-aligned frames satisfy all three with room to spare.
 * Legacy (v1) puts all three in one contiguous page-aligned region
 * addressed by QueuePFN (see virtio_mmio.c).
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
 * Full read/write fence separating normal-memory ring updates from the
 * device's view of them.  `fence rw, rw` is the conservative form the
 * virtio split-queue publish/observe points require.
 */
static inline void virtio_fence(void)
{
    asm volatile("fence rw, rw" ::: "memory");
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

typedef struct virtio_mmio_dev
{
    uint64_t phys;        /* MMIO window physical address */
    uint64_t base;        /* direct-map virtual address of the window */
    uint32_t version;
    uint32_t device_id;
    uint32_t vendor_id;
    uint32_t features_lo;  /* negotiated driver features, low word */
    uint32_t features_hi;  /* negotiated driver features, high word */
    virtio_queue_t queue;
} virtio_mmio_t;

/* Return codes. */
#define VIRTIO_MMIO_OK       0
#define VIRTIO_MMIO_NODEV    1  /* empty slot: no device behind the window */
#define VIRTIO_MMIO_ERR   (-1)

/*
 * virtio_mmio_probe - Read the identity registers of one MMIO window
 *
 * @dev: device state to fill (base/phys/version/device_id/vendor_id)
 * @phys: physical address of the window
 *
 * No reset or handshake is performed.  Returns VIRTIO_MMIO_NODEV for an
 * empty slot (bad magic or device id 0), VIRTIO_MMIO_OK otherwise.
 */
int virtio_mmio_probe(virtio_mmio_t *dev, uint64_t phys);

/*
 * virtio_mmio_init - Reset, negotiate features and set up queue 0
 *
 * @dev: probed device
 * @accept_lo/@accept_hi: extra feature bits the driver is willing to
 *   accept (the transport always requires VIRTIO_F_VERSION_1 for a modern
 *   device).  Bits the device does not offer are dropped.
 *
 * Performs the full status handshake:
 *   reset -> ACKNOWLEDGE -> DRIVER -> feature negotiation ->
 *   FEATURES_OK (read back) -> queue 0 (desc/avail/used, QueueReady) ->
 *   DRIVER_OK.
 *
 * Returns VIRTIO_MMIO_OK or VIRTIO_MMIO_ERR (unsupported version,
 * device rejected the features, no queue memory, ...).
 */
int virtio_mmio_init(virtio_mmio_t *dev, uint32_t accept_lo,
                     uint32_t accept_hi);

/*
 * Multi-queue form of the handshake, for drivers that own more than one
 * virtqueue (virtio-net has RX and TX).  The sequence is
 *
 *   virtio_mmio_init_begin()      reset, features, FEATURES_OK
 *   virtio_mmio_setup_queue()     once per queue, with its own rings
 *   virtio_mmio_init_complete()    DRIVER_OK
 *
 * virtio_mmio_init() is exactly begin + setup_queue(0, &dev->queue) +
 * complete.
 */
int virtio_mmio_init_begin(virtio_mmio_t *dev, uint32_t accept_lo,
                          uint32_t accept_hi);
int virtio_mmio_setup_queue(virtio_mmio_t *dev, uint16_t index,
                           virtio_queue_t *q);
int virtio_mmio_init_complete(virtio_mmio_t *dev);

/* Write QueueNotify for @index. */
void virtio_mmio_notify_queue(virtio_mmio_t *dev, uint16_t index);

/* Acknowledge the device interrupt (InterruptStatus -> InterruptACK). */
void virtio_mmio_ack_interrupt(virtio_mmio_t *dev);

/*
 * Add @head to the available ring, publishing it with the two fences the
 * split-virtqueue needs (ring entry before idx, idx before the notify).
 * The caller writes the descriptors first and calls notify() afterwards.
 */
void virtio_mmio_add_avail(virtio_mmio_t *dev, uint16_t head);

/* Write QueueNotify for queue 0. */
void virtio_mmio_notify(virtio_mmio_t *dev);

/*
 * Poll used->idx until the device consumes the next entry, then read the
 * used element (with a read fence after observing the index change) and
 * acknowledge the device interrupt.
 *
 * @poll_limit: bounded number of iterations, so a wedged device cannot
 *   hang the kernel.
 *
 * Returns 0 with *id_out and *len_out filled, or -1 on timeout.
 */
int virtio_mmio_wait_used(virtio_mmio_t *dev, uint32_t poll_limit,
                         uint32_t *id_out, uint32_t *len_out);

/* 32-bit read at byte offset @off inside the device config space. */
uint32_t virtio_mmio_config_read32(virtio_mmio_t *dev, uint32_t off);

/* 32-bit write at byte offset @off inside the device config space. */
void virtio_mmio_config_write32(virtio_mmio_t *dev, uint32_t off, uint32_t value);

/* ConfigGeneration, for a stable multi-word config read. */
uint32_t virtio_mmio_config_generation(virtio_mmio_t *dev);

#endif /* ARCH_VIRTIO_H */
