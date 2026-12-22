// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libc/include/device.h
#ifndef DEVICE_H
#define DEVICE_H

#include <stddef.h>
#include <stdint.h>

/*
 * Device capabilities and Dynamic Device Manager ABI (syscalls 76..81, 97..100).
 *
 *   device_open(name, access)                         inspection (read-only PCI config only; no MMIO/IRQ)
 *   mmio_map(fd, vaddr)                               map register window
 *   io_in(fd, port, width) / io_out(fd, port, val, w) x86 port access
 *   dma_create(size) / dma_phys(fd)                   DMA buffer + phys addr
 *   device_list(buf, max, seq_out)                    active device snapshot
 *   device_claim(id, gen, access, owner_gen_out)      exclusive driver claim
 *   device_release(fd)                                revoke claim + unmap MMIO
 *   device_poll_event(after_seq_inout, ev_out)        next lifecycle event
 */
#define DEVICE_ACCESS_READ     (1u << 0)
#define DEVICE_ACCESS_WRITE    (1u << 1)
#define DEVICE_ACCESS_TRANSFER (1u << 7)

#define DEVICE_KIND_OTHER  0u
#define DEVICE_KIND_BLOCK  1u
#define DEVICE_KIND_NET    2u
#define DEVICE_KIND_GPU    3u
#define DEVICE_KIND_INPUT  4u
#define DEVICE_KIND_AUDIO  5u
#define DEVICE_KIND_USB    6u

#define DEVICE_BUS_NONE        0u
#define DEVICE_BUS_PCI         1u
#define DEVICE_BUS_VIRTIO_MMIO 2u
#define DEVICE_BUS_PLATFORM    3u
#define DEVICE_BUS_ISA         4u
#define DEVICE_BUS_VIRTUAL     5u

#define DEVICE_STATE_UNBOUND     0u
#define DEVICE_STATE_CLAIMED     1u
#define DEVICE_STATE_REMOVED     2u
#define DEVICE_STATE_QUARANTINED 3u

#define DEVICE_FLAG_IRQ_SHARED   (1u << 0)
#define DEVICE_FLAG_NO_DMA       (1u << 1)

#define DEVICE_IRQ_WAIT_INFINITE 0xFFFFFFFFu

#define DEVICE_OWNER_NONE   0u
#define DEVICE_OWNER_KERNEL 1u
#define DEVICE_OWNER_USER   2u

#define DEVICE_EVENT_ADDED    1u
#define DEVICE_EVENT_REMOVED  2u
#define DEVICE_EVENT_CLAIMED  3u
#define DEVICE_EVENT_RELEASED 4u
#define DEVICE_EVENT_REVOKED  5u

#define DEVICE_MAX      64u
#define DEVICE_NAME_MAX 40u

typedef struct mupix_device_info
{
    uint32_t dev_id;
    uint32_t dev_gen;
    uint32_t bus_type;
    uint32_t kind;
    uint32_t vendor_id;
    uint32_t device_id;
    uint32_t class_code;
    uint32_t state;
    uint32_t owner_kind;
    uint32_t owner_pid;
    uint32_t owner_gen;
    uint32_t irq;
    uint64_t bus_addr;
    uint64_t mmio_base;
    uint64_t mmio_size;
    uint32_t io_base;
    uint32_t io_size;
    uint32_t flags;
    uint32_t reserved;
    char     name[DEVICE_NAME_MAX];
} mupix_device_info_t;

_Static_assert(sizeof(mupix_device_info_t) == 128,
               "mupix_device_info_t ABI size must be 128 bytes");

typedef struct mupix_device_event
{
    uint64_t seq;
    uint32_t type;
    uint32_t dev_id;
    uint32_t dev_gen;
    uint32_t owner_gen;
    uint32_t bus_type;
    uint32_t kind;
    char     name[32];
} mupix_device_event_t;

_Static_assert(sizeof(mupix_device_event_t) == 64,
               "mupix_device_event_t ABI size must be 64 bytes");

#if __SIZEOF_POINTER__ == 4
#define MUPIX_DEVICE_AREA_BASE 0xA0000000u
#else
#define MUPIX_DEVICE_AREA_BASE 0x3F00000000ull
#endif
#define MUPIX_DEVICE_AREA_SIZE 0x10000000u

int device_open(const char *name, unsigned int access);
int device_list(mupix_device_info_t *buf, unsigned int max, uint64_t *seq_out);
int device_claim(uint32_t dev_id, uint32_t expected_gen, unsigned int access,
                 uint32_t *owner_gen_out);
int device_release(int dev_fd);
int device_poll_event(uint64_t *after_seq_inout, mupix_device_event_t *ev_out);

/* Map the device's MMIO window at vaddr (page aligned, in the area above). */
int mmio_map(int dev_fd, void *vaddr);

/* x86 port access inside the device's recorded range (riscv64: ENODEV). */
int io_in(int dev_fd, uint32_t port, uint32_t width);
int io_out(int dev_fd, uint32_t port, uint32_t value, uint32_t width);

/* A DMA-capable buffer: shm_create plus a physical-address query. */
int dma_create(unsigned int size);
uintptr_t dma_phys(int fd);

/* Driver SDK hardware resource syscalls (syscalls 101..106, 108). */
int device_irq_wait(int dev_fd, uint32_t timeout_ms, uint32_t *count_out);
int device_irq_ack(int dev_fd);
int device_dma_alloc(int dev_fd, size_t size, uint32_t flags);
int device_dma_quiesce(int dev_fd);
int device_mmio_unmap(int dev_fd, void *vaddr);
int device_info(int dev_fd, mupix_device_info_t *out);
int device_pci_read(int dev_fd, uint32_t offset, uint32_t width,
                    uint32_t *val_out);

/* Init device policy (CAP_DEVICE_CLAIM): owner/group/mode of /devices nodes. */
int device_set_security(const char *match, unsigned int uid,
                        unsigned int gid, unsigned int mode);
#endif /* DEVICE_H */
