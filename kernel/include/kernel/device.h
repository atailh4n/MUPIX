// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_DEVICE_H
#define KERNEL_DEVICE_H

#include <stddef.h>
#include <stdint.h>
#include <kernel/types.h>
#include <cred.h>

/**
 * Dynamic Kernel Device Manager (MUPIX 0.7-C, DRIVER_MODEL.md).
 *
 * Manages hardware device registrations (both early boot probes and dynamic
 * runtime hotplug), unique (dev_id, dev_gen) generation-protected handles,
 * bus/hardware identity metadata, atomic single-owner claims (kernel or
 * ring-3 driver) with per-claim ownership generations (owner_gen), capability
 * revocation (including immediate MMIO VMA unmap on release), and a sequence-
 * numbered event ring for userland driver managers.
 *
 * Syscalls:
 *   76 mmio_map(dev_fd, vaddr)
 *   77 io_in(dev_fd, port, width)
 *   78 io_out(dev_fd, port, value, width)
 *   81 device_open(name, access)
 *   97 device_list(buf, max, seq_out)
 *   98 device_claim(dev_id, expected_gen, access, owner_gen_out)
 *   99 device_release(dev_fd)
 *  100 device_poll_event(after_seq_inout, event_out)
 */

/* Device classes / kinds. */
#define DEVICE_KIND_OTHER  0u
#define DEVICE_KIND_BLOCK  1u
#define DEVICE_KIND_NET    2u
#define DEVICE_KIND_GPU    3u
#define DEVICE_KIND_INPUT  4u
#define DEVICE_KIND_AUDIO  5u
#define DEVICE_KIND_USB    6u

/* Bus / transport types. */
#define DEVICE_BUS_NONE        0u
#define DEVICE_BUS_PCI         1u
#define DEVICE_BUS_VIRTIO_MMIO 2u
#define DEVICE_BUS_PLATFORM    3u
#define DEVICE_BUS_ISA         4u
#define DEVICE_BUS_VIRTUAL     5u

/* Device slot lifecycle states. */
#define DEVICE_STATE_UNBOUND     0u
#define DEVICE_STATE_CLAIMED     1u
#define DEVICE_STATE_REMOVED     2u
#define DEVICE_STATE_QUARANTINED 3u /* unquiesced DMA on crash/revoke; out of service */

/* Ownership kinds (single-owner rule covers both kernel and user drivers). */
#define DEVICE_OWNER_NONE   0u
#define DEVICE_OWNER_KERNEL 1u
#define DEVICE_OWNER_USER   2u

/* Event types emitted into the monotonic event ring. */
#define DEVICE_EVENT_ADDED    1u
#define DEVICE_EVENT_REMOVED  2u
#define DEVICE_EVENT_CLAIMED  3u
#define DEVICE_EVENT_RELEASED 4u
#define DEVICE_EVENT_REVOKED  5u

/* Device flags. */
#define DEVICE_FLAG_IRQ_SHARED (1u << 0)
#define DEVICE_FLAG_NO_DMA     (1u << 1)

/* Default per-device DMA allocation cap (2 MiB) when desc->dma_limit == 0. */
#define DEVICE_DEFAULT_DMA_LIMIT (2u * 1024u * 1024u)

/* Special timeout_ms value for device_irq_wait() meaning wait indefinitely. */
#define DEVICE_IRQ_WAIT_INFINITE 0xFFFFFFFFu

/* Dynamic registry capacity and naming bounds. */
#define DEVICE_MAX            64u
#define DEVICE_NAME_MAX       40u
#define DEVICE_EVENT_RING_CAP 64u

/* Pack a PCI BDF (domain, bus, slot, func) into bus_addr. */
static inline uint64_t device_pci_addr(uint16_t domain, uint8_t bus,
                                       uint8_t slot, uint8_t func)
{
    return ((uint64_t)domain << 32) | ((uint64_t)bus << 16) |
           ((uint64_t)slot << 8) | (uint64_t)(func & 0x7u);
}

/*
 * Registration descriptor passed by bus enumerators / arch drivers.
 * Unused fields may be zero-initialized.
 */
typedef struct device_desc
{
    const char *name;      /* unique name below /devices, e.g. "vda", "hda" */
    uint32_t kind;         /* DEVICE_KIND_* */
    uint32_t bus_type;     /* DEVICE_BUS_* */
    uint32_t vendor_id;
    uint32_t device_id;
    uint32_t class_code;
    uint64_t bus_addr;     /* unique address within bus_type */
    phys_addr_t mmio_base;
    size_t mmio_size;
    uint32_t io_base;
    uint32_t io_size;
    uint32_t irq;
    uint32_t flags;        /* DEVICE_FLAG_* */
    uint32_t dma_limit;    /* per-device DMA byte cap (0 = DEVICE_DEFAULT_DMA_LIMIT) */
} device_desc_t;

/*
 * Cross-architecture 128-byte device snapshot record (shared ABI with
 * libc/include/device.h).  Zero padding on i386, amd64 and riscv64.
 */
typedef struct mupix_device_info
{
    uint32_t dev_id;        /* 0..3:   1-based registry id */
    uint32_t dev_gen;       /* 4..7:   slot generation (bumped on reuse) */
    uint32_t bus_type;      /* 8..11:  DEVICE_BUS_* */
    uint32_t kind;          /* 12..15: DEVICE_KIND_* */
    uint32_t vendor_id;     /* 16..19 */
    uint32_t device_id;     /* 20..23 */
    uint32_t class_code;    /* 24..27 */
    uint32_t state;         /* 28..31: DEVICE_STATE_* */
    uint32_t owner_kind;    /* 32..35: DEVICE_OWNER_* */
    uint32_t owner_pid;     /* 36..39 */
    uint32_t owner_gen;     /* 40..43 */
    uint32_t irq;           /* 44..47 */
    uint64_t bus_addr;      /* 48..55 */
    uint64_t mmio_base;     /* 56..63 */
    uint64_t mmio_size;     /* 64..71 */
    uint32_t io_base;       /* 72..75 */
    uint32_t io_size;       /* 76..79 */
    uint32_t flags;         /* 80..83 */
    uint32_t reserved;      /* 84..87 */
    char     name[DEVICE_NAME_MAX]; /* 88..127 */
} mupix_device_info_t;

_Static_assert(sizeof(mupix_device_info_t) == 128,
               "mupix_device_info_t ABI size must be 128 bytes");

/*
 * Cross-architecture 64-byte device lifecycle event (shared ABI with
 * libc/include/device.h).
 */
typedef struct mupix_device_event
{
    uint64_t seq;           /* 0..7:   monotonic event sequence */
    uint32_t type;          /* 8..11:  DEVICE_EVENT_* */
    uint32_t dev_id;        /* 12..15 */
    uint32_t dev_gen;       /* 16..19 */
    uint32_t owner_gen;     /* 20..23 */
    uint32_t bus_type;      /* 24..27 */
    uint32_t kind;          /* 28..31 */
    char     name[32];      /* 32..63 */
} mupix_device_event_t;

_Static_assert(sizeof(mupix_device_event_t) == 64,
               "mupix_device_event_t ABI size must be 64 bytes");

/**
 * device_register - Register one hardware device (boot or runtime hotplug)
 *
 * Works both before device_init() (queued in the registry and published when
 * device_init() runs) and dynamically afterwards (published immediately under
 * /devices/<name> with a DEVICE_EVENT_ADDED event).  Rejects duplicate active
 * names or duplicate active (bus_type, bus_addr) pairs.
 *
 * Returns 0 on success or a negative errno (-EINVAL, -EEXIST, -ENOSPC, -ENOMEM).
 */
int device_register(const device_desc_t *desc);

/* Reserve a boot driver before device_init publishes the registry. */
int device_register_kernel(const device_desc_t *desc);

/**
 * device_register_ex - Like device_register(), returning (dev_id, dev_gen)
 */
int device_register_ex(const device_desc_t *desc, uint32_t *out_dev_id,
                       uint32_t *out_dev_gen);

/**
 * device_exists - Check whether an active device already holds (@bus_type, @bus_addr)
 */
int device_exists(uint32_t bus_type, uint64_t bus_addr);

/**
 * device_unregister - Dynamically remove a device and invalidate its handles
 *
 * Verifies @dev_id and @expected_gen under device_lock, marks the device and
 * any active claim revoked, unlinks /devices/<name>, emits DEVICE_EVENT_REMOVED,
 * and frees the slot for future reuse at a higher generation.
 * Returns 0 or -ENODEV / -EINVAL.
 */
int device_unregister(uint32_t dev_id, uint32_t expected_gen);

/**
 * device_unregister_by_name - Dynamically remove a device by name
 */
int device_unregister_by_name(const char *name);

/**
 * device_kernel_claim / device_kernel_release - Kernel-driver ownership
 *
 * Enforces the same single-owner rule for in-kernel drivers: once claimed by
 * the kernel, userland device_claim() receives -EBUSY until released.
 */
int device_kernel_claim(uint32_t dev_id, uint32_t expected_gen,
                        uint32_t *out_owner_gen);
int device_kernel_release(uint32_t dev_id, uint32_t expected_gen,
                          uint32_t owner_gen);

/**
 * device_revoke - Force-revoke current ownership (hot-unplug / recovery)
 *
 * Invalidates any active claim capability (future I/O fails with -ENODEV),
 * bumps owner_gen, clears ownership to DEVICE_OWNER_NONE, and emits
 * DEVICE_EVENT_REVOKED.
 */
int device_revoke(uint32_t dev_id, uint32_t expected_gen);

/**
 * device_init - Create /devices and publish all boot-registered devices
 */
int device_init(void);

/**
 * device_open - Open a named device node under /devices
 *
 * The node's object_security_t and the caller's credential decide
 * (@access is the requested OBJECT_ACCESS_* mask); hardware I/O on the
 * resulting handle still requires a claim.
 */
int device_open(const char *name, uint32_t access);

/**
 * device_set_security - Apply an owner/group/mode policy to device nodes
 *
 * @match is a /devices node name, a device kind class name ("block", "net",
 * "gpu", "input", "audio", "usb", "other") or "*".  Requires
 * CAP_DEVICE_CLAIM.  Called by init with /etc/mupix/devices.policy before
 * services start; returns 0, -ENOENT when nothing matched, or a negative
 * errno.
 */
int device_set_security(const char *match, uid_t uid, gid_t gid,
                        uint32_t mode);

/**
 * device_list - Snapshot active devices and current event sequence (syscall 97)
 */
int device_list(mupix_device_info_t *out, uint32_t max, uint64_t *seq_out);

/**
 * device_claim - Atomically claim exclusive ownership of (dev_id, expected_gen)
 *                and install a generation-stamped capability fd (syscall 98)
 */
int device_claim(uint32_t dev_id, uint32_t expected_gen, uint32_t access,
                 uint32_t *out_owner_gen);

/**
 * device_release - Release ownership, revoke capability & unmap MMIO (syscall 99)
 */
int device_release(int dev_fd);

/**
 * device_poll_event - Fetch next event after *@after_seq_inout (syscall 100)
 *
 * Returns 0 (and advances *@after_seq_inout), -EAGAIN when caught up, or
 * -ERANGE if events were dropped (caller must resync via device_list()).
 */
int device_poll_event(uint64_t *after_seq_inout, mupix_device_event_t *out);

/** device_mmio_map - Map a device's MMIO window into the caller (syscall 76). */
int device_mmio_map(int dev_fd, uintptr_t vaddr);

/** device_io_in - Read an x86 I/O port of a device (syscall 77). */
int device_io_in(int dev_fd, uint32_t port, uint32_t width);

/** device_io_out - Write an x86 I/O port of a device (syscall 78). */
int device_io_out(int dev_fd, uint32_t port, uint32_t value, uint32_t width);

/**
 * arch_device_irq_enable / arch_device_irq_disable - Arch PIC/IOAPIC/PLIC hooks
 *
 * Weak no-op defaults live in kernel/device/device.c; i386 and amd64 provide
 * strong implementations that unmask/mask the hardware IRQ line only while at
 * least one active device listens on it (preserving shared-IRQ neighbors).
 */
void arch_device_irq_enable(uint32_t irq);
void arch_device_irq_disable(uint32_t irq);

/**
 * device_irq_dispatch - Deliver a hardware IRQ to all listening devices on @irq
 *
 * Called from arch interrupt handlers.  Shared-IRQ safe: increments pending
 * counts and wakes every enabled, unmasked device bound to @irq while tracking
 * in-flight dispatchers so device revocation waits for completion.
 */
void device_irq_dispatch(uint32_t irq);

/** device_irq_wait - Wait/poll for device interrupts (syscall 101). */
int device_irq_wait(int dev_fd, uint32_t timeout_ms, uint32_t *count_out);

/** device_irq_ack - Acknowledge & unmask device interrupt delivery (syscall 102). */
int device_irq_ack(int dev_fd);

/** device_dma_alloc - Allocate a device-scoped, quota-checked DMA buffer (syscall 103). */
int device_dma_alloc(int dev_fd, size_t size, uint32_t flags);

/** device_dma_quiesce - Mark device DMA engine stopped so buffers free safely (syscall 104). */
int device_dma_quiesce(int dev_fd);

/** device_mmio_unmap - Unmap a device MMIO window with SMP TLB shootdown (syscall 105). */
int device_mmio_unmap(int dev_fd, uintptr_t vaddr);

/** device_get_info - Query descriptor/resources of an owned device handle (syscall 106). */
int device_get_info(int dev_fd, mupix_device_info_t *out);

/**
 * device_pci_read - Read 1/2/4 bytes from the device's own standard
 * 256-byte PCI configuration space (syscall 108, MUPIX 0.9-D).
 *
 * Scoped strictly to the BDF recorded in the DEVICE_BUS_PCI descriptor;
 * accepts a namespace handle with READ access (inspection) or a live claim
 * handle, refuses non-PCI devices, revoked/stale handles, a quarantined
 * device, and out-of-range or misaligned offsets.  It never writes.
 */
int device_pci_read(int dev_fd, uint32_t offset, uint32_t width,
                    uint32_t *val_out);

struct object_header;
struct process;

/**
 * device_mmio_on_vma_release - Detach @proc from @object's active MMIO mapper
 * list when a VMA_KIND_DEVICE node is torn down (exec / process_free).
 */
void device_mmio_on_vma_release(struct object_header *object,
                                struct process *proc);

/**
 * device_dma_on_buffer_release - Kernel-internal hook called from shm_destroy()
 *
 * Returns 0 if the physical frames are safe to return to the PMM, or 1 if the
 * device lost ownership without DMA quiesce (frames must be quarantined).
 */
int device_dma_on_buffer_release(uint32_t dev_id, uint32_t dev_gen,
                                 uint32_t owner_gen, size_t size);

/*
 * User/device MMIO area (mirrored in libc/include/device.h).
 */
#if defined(__i386__)
#define DEVICE_MMIO_AREA_BASE 0xA0000000u
#else
#define DEVICE_MMIO_AREA_BASE 0x3F00000000ull
#endif
#define DEVICE_MMIO_AREA_SIZE 0x10000000u
#define DEVICE_PAGE_SIZE 4096u

/* Pure helpers (host-tested in tests/test_device.c). */
static inline int device_mmio_area_ok(uintptr_t vaddr, size_t len,
                                      uintptr_t area_base, size_t area_size)
{
    if (len == 0 || area_size == 0)
        return 0;
    if ((vaddr & (DEVICE_PAGE_SIZE - 1)) != 0)
        return 0;
    if (vaddr < area_base)
        return 0;
    if (len > area_size || vaddr - area_base > area_size - len)
        return 0;
    return 1;
}

static inline int device_port_range_ok(uint32_t port, uint32_t width,
                                       uint32_t io_base, uint32_t io_size)
{
    uint32_t off;

    if (width != 1 && width != 2 && width != 4)
        return 0;
    if (io_size == 0 || port < io_base)
        return 0;
    off = port - io_base;
    if (off >= io_size)
        return 0;
    return width <= io_size - off;
}

static inline int device_pci_offset_ok(uint32_t offset, uint32_t width)
{
    if (width != 1u && width != 2u && width != 4u)
        return 0;
    if (offset >= 256u || width > 256u - offset)
        return 0;
    if ((offset & (width - 1u)) != 0)
        return 0;
    return 1;
}

#endif /* KERNEL_DEVICE_H */
