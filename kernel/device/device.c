// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/device.h>

#include <kernel/audit.h>
#include <kernel/console.h>
#include <kernel/errno.h>
#include <kernel/errno_map.h>
#include <kernel/fd.h>
#include <kernel/kmalloc.h>
#include <kernel/object.h>
#include <kernel/process.h>
#include <kernel/sched.h>
#include <kernel/shmem.h>
#include <kernel/task.h>
#include <kernel/time.h>
#include <kernel/vma.h>

#include <arch/paging.h>
#include <arch/spinlock.h>

#include <cred.h>
#include <mupix_ids.h>

#if defined(__i386__) || defined(__x86_64__)
#include <arch/io.h>
#endif

#include <string.h>

/*
 * Dynamic Kernel Device Manager (MUPIX 0.7-C, DRIVER_MODEL.md).
 *
 * LOCKING
 *   device_lock is a leaf spinlock protecting device_slots[] and the
 *   event ring buffer.  It is NEVER held across object_insert, object_remove,
 *   object_dereference, fd_lock, mm_lock, kmalloc, or console output.
 *
 * LIFETIME & GENERATION SAFETY
 *   - Every slot carries a monotonic dev_gen (bumped whenever a slot is
 *     allocated; never 0) and owner_gen (bumped on every claim/release/revoke).
 *   - Unregistering a device marks both its namespace object and any active
 *     claimed capability object revoked (body->revoked = 1), unlinks its
 *     /devices/<name> entry, emits DEVICE_EVENT_REMOVED, and frees the slot
 *     for future reuse at dev_gen + 1.
 *   - A claimed capability object tracks live handles via handle_add /
 *     handle_remove: when the owning process closes the last handle (or
 *     crashes/exits), ownership is automatically released and
 *     DEVICE_EVENT_RELEASED is recorded.
 */

#define DEVICE_MMIO_PROCS_MAX 8u

typedef struct device_body
{
    char name[DEVICE_NAME_MAX];
    phys_addr_t mmio_base;
    size_t mmio_size;
    uint32_t io_base;
    uint32_t io_size;
    uint32_t irq;
    uint32_t flags;
    uint32_t kind;
    uint32_t bus_type;
    uint32_t vendor_id;
    uint32_t device_id;
    uint32_t class_code;
    uint64_t bus_addr;

    uint32_t dev_id;      /* 1-based slot id */
    uint32_t dev_gen;     /* generation of the device when created */
    uint32_t owner_gen;   /* ownership generation (for claimed capabilities) */
    uint32_t handle_refs; /* atomic live handles for this object */
    uint8_t is_claim;     /* 1 = exclusive claim capability, 0 = namespace obj */
    uint8_t revoked;      /* 1 = permanently invalidated */

    /*
     * Non-owning list of processes holding live VMA_KIND_DEVICE mappings to
     * this object (protected by device_lock).  Entries are cleared by
     * device_mmio_unmap(), device_unmap_all_vmas(), or process_release_mappings()
     * (which always runs before process_free() can kfree(proc)).
     */
    process_t *mmio_procs[DEVICE_MMIO_PROCS_MAX];
    uint32_t   mmio_counts[DEVICE_MMIO_PROCS_MAX];
} device_body_t;

typedef struct device_slot
{
    uint8_t active;
    uint8_t published;
    uint32_t dev_gen;
    uint32_t state;
    uint32_t owner_kind;
    uint32_t owner_pid;
    uint32_t owner_gen;

    char name[DEVICE_NAME_MAX];
    uint32_t kind;
    uint32_t bus_type;
    uint32_t vendor_id;
    uint32_t device_id;
    uint32_t class_code;
    uint64_t bus_addr;
    phys_addr_t mmio_base;
    size_t mmio_size;
    uint32_t io_base;
    uint32_t io_size;
    uint32_t irq;
    uint32_t flags;

    object_header_t *object;       /* kernel-owned ref for /devices/<name> */
    object_header_t *claim_object; /* non-owning back-ptr cleared at destroy */

    /* IRQ delivery, masking & in-flight drain state (0.7-E). */
    uint8_t irq_enabled;
    uint8_t irq_masked;
    uint32_t irq_pending;
    uint32_t irq_in_flight;
    wait_queue_t irq_waiters;

    /* Per-device DMA quota & IOMMU-less quarantine state (0.7-E). */
    uint32_t dma_limit;
    uint32_t dma_allocated_bytes;
    uint32_t dma_active_count;
    uint8_t dma_quiesced;
    uint8_t quarantined;
    uint32_t last_quiesced_dev_gen;
    uint32_t last_quiesced_owner_gen;
} device_slot_t;

static spinlock_t device_lock = SPINLOCK_INIT;
static device_slot_t device_slots[DEVICE_MAX];
static object_header_t *device_directory;

static mupix_device_event_t device_events[DEVICE_EVENT_RING_CAP];
static uint64_t device_event_seq; /* monotonic; 0 = no events yet */

/* Weak default arch IRQ hooks (overridden by arch/i386 & arch/amd64). */
__attribute__((weak)) void arch_device_irq_enable(uint32_t irq) { (void)irq; }
__attribute__((weak)) void arch_device_irq_disable(uint32_t irq) { (void)irq; }
/* Weak default PCI config read hook (overridden by arch/<arch>/drivers/pci.c). */
__attribute__((weak)) int arch_pci_config_read(uint8_t bus, uint8_t slot,
                                               uint8_t func, uint16_t off,
                                               uint8_t width, uint32_t *out)
{
    (void)bus; (void)slot; (void)func; (void)off; (void)width; (void)out;
    return -1;
}
/* Weak default for host unit tests that do not link kernel/process/process.c. */
__attribute__((weak)) void process_dereference(process_t *proc)
{
    if (proc)
        __atomic_sub_fetch(&proc->refcount, 1u, __ATOMIC_ACQ_REL);
}

/* Forward declarations for IRQ/DMA/MMIO lifecycle helpers. */
static void device_irq_silence_locked(device_slot_t *slot);
static void device_irq_drain_in_flight(const device_slot_t *slot);
static void device_finalize_dma_locked(device_slot_t *slot, int keep_active);
static void device_unmap_all_vmas(object_header_t *object);

static void device_object_destroy(object_header_t *object);
static void device_handle_add(object_header_t *object, uint32_t granted);
static void device_handle_remove(object_header_t *object, uint32_t granted);

static object_type_t device_object_type = {
    .name = "device",
    .parse = NULL,
    .destroy = device_object_destroy,
    .handle_add = device_handle_add,
    .handle_remove = device_handle_remove,
};

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static void copy_name(char *dst, size_t cap, const char *src)
{
    size_t i = 0;

    if (!dst || cap == 0)
        return;
    if (src)
    {
        while (i + 1 < cap && src[i] != '\0')
        {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

static int device_name_valid(const char *name)
{
    size_t len = 0;

    if (!name || name[0] == '\0')
        return 0;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return 0;
    for (const char *p = name; *p; p++)
    {
        if (*p == '/')
            return 0;
        len++;
        if (len >= DEVICE_NAME_MAX)
            return 0;
    }
    return 1;
}

static uint32_t bump_gen(uint32_t g)
{
    g++;
    return g == 0 ? 1u : g;
}

/* Record an event into the ring buffer.  Caller holds device_lock. */
static void device_emit_event_locked(uint32_t type, const device_slot_t *slot,
                                     uint32_t dev_id)
{
    const uint64_t seq = ++device_event_seq;
    mupix_device_event_t *ev =
        &device_events[(uint32_t)((seq - 1u) % DEVICE_EVENT_RING_CAP)];

    memset(ev, 0, sizeof(*ev));
    ev->seq = seq;
    ev->type = type;
    ev->dev_id = dev_id;
    ev->dev_gen = slot->dev_gen;
    ev->owner_gen = slot->owner_gen;
    ev->bus_type = slot->bus_type;
    ev->kind = slot->kind;
    copy_name(ev->name, sizeof(ev->name), slot->name);
}

static void fill_body_from_slot(device_body_t *body, const device_slot_t *slot,
                                uint32_t dev_id, uint8_t is_claim,
                                uint32_t owner_gen)
{
    copy_name(body->name, sizeof(body->name), slot->name);
    body->mmio_base = slot->mmio_base;
    body->mmio_size = slot->mmio_size;
    body->io_base = slot->io_base;
    body->io_size = slot->io_size;
    body->irq = slot->irq;
    body->flags = slot->flags;
    body->kind = slot->kind;
    body->bus_type = slot->bus_type;
    body->vendor_id = slot->vendor_id;
    body->device_id = slot->device_id;
    body->class_code = slot->class_code;
    body->bus_addr = slot->bus_addr;
    body->dev_id = dev_id;
    body->dev_gen = slot->dev_gen;
    body->owner_gen = owner_gen;
    body->handle_refs = 0;
    body->is_claim = is_claim;
    body->revoked = 0;
    memset(body->mmio_procs, 0, sizeof(body->mmio_procs));
    memset(body->mmio_counts, 0, sizeof(body->mmio_counts));
}

static void fill_info_from_slot(mupix_device_info_t *info,
                                const device_slot_t *slot, uint32_t dev_id)
{
    memset(info, 0, sizeof(*info));
    info->dev_id = dev_id;
    info->dev_gen = slot->dev_gen;
    info->bus_type = slot->bus_type;
    info->kind = slot->kind;
    info->vendor_id = slot->vendor_id;
    info->device_id = slot->device_id;
    info->class_code = slot->class_code;
    info->state = slot->state;
    info->owner_kind = slot->owner_kind;
    info->owner_pid = slot->owner_pid;
    info->owner_gen = slot->owner_gen;
    info->irq = slot->irq;
    info->bus_addr = slot->bus_addr;
    info->mmio_base = (uint64_t)slot->mmio_base;
    info->mmio_size = (uint64_t)slot->mmio_size;
    info->io_base = slot->io_base;
    info->io_size = slot->io_size;
    info->flags = slot->flags;
    copy_name(info->name, sizeof(info->name), slot->name);
}

static void device_print(const device_slot_t *dev, uint32_t dev_id)
{
    console_puts("[OK] device: /devices/");
    console_puts(dev->name);
    console_puts(" [id=");
    console_putdec(dev_id);
    console_puts(" gen=");
    console_putdec(dev->dev_gen);
    console_puts(" ");

    switch (dev->kind)
    {
    case DEVICE_KIND_BLOCK: console_puts("block"); break;
    case DEVICE_KIND_NET:   console_puts("net");   break;
    case DEVICE_KIND_GPU:   console_puts("gpu");   break;
    case DEVICE_KIND_INPUT: console_puts("input"); break;
    case DEVICE_KIND_AUDIO: console_puts("audio"); break;
    case DEVICE_KIND_USB:   console_puts("usb");   break;
    default:                console_puts("device"); break;
    }

    if (dev->mmio_size != 0)
    {
        console_puts(", mmio 0x");
        console_put_hex((uintptr_t)dev->mmio_base);
        console_puts("-0x");
        console_put_hex((uintptr_t)(dev->mmio_base + dev->mmio_size - 1));
    }
    if (dev->io_size != 0)
    {
        console_puts(", io 0x");
        console_put_hex(dev->io_base);
        console_puts("-0x");
        console_put_hex(dev->io_base + dev->io_size - 1);
    }
    console_puts("]\n");
}

/* ------------------------------------------------------------------ */
/* Object lifecycle callbacks (claim auto-release on close/exit)       */
/* ------------------------------------------------------------------ */

static void device_handle_add(object_header_t *object, uint32_t granted)
{
    device_body_t *body = object_body(object);
    (void)granted;

    if (body)
        __atomic_add_fetch(&body->handle_refs, 1, __ATOMIC_ACQ_REL);
}

static void device_handle_remove(object_header_t *object, uint32_t granted)
{
    device_body_t *body = object_body(object);
    uint32_t irq;
    (void)granted;

    if (!body)
        return;

    if (__atomic_sub_fetch(&body->handle_refs, 1, __ATOMIC_ACQ_REL) != 0)
        return;

    if (!body->is_claim || body->dev_id == 0 || body->dev_id > DEVICE_MAX)
        return;

    /*
     * Last handle to an exclusive claim capability closed (e.g. driver
     * crashed or exited): revoke the capability, silence IRQ, quarantine if
     * unquiesced DMA buffers remain, and release the device slot.
     */
    spin_lock_irqsave(&device_lock, &irq);
    body->revoked = 1;
    device_slot_t *slot = &device_slots[body->dev_id - 1];
    if (slot->claim_object == object)
        slot->claim_object = NULL;
    int need_drain = 0;
    if (slot->active && slot->dev_gen == body->dev_gen &&
        slot->owner_kind == DEVICE_OWNER_USER &&
        slot->owner_gen == body->owner_gen)
    {
        device_irq_silence_locked(slot);
        device_finalize_dma_locked(slot, 1);
        slot->owner_kind = DEVICE_OWNER_NONE;
        slot->owner_pid = 0;
        slot->state = slot->quarantined ? DEVICE_STATE_QUARANTINED
                                        : DEVICE_STATE_UNBOUND;
        slot->owner_gen = bump_gen(slot->owner_gen);
        device_emit_event_locked(DEVICE_EVENT_RELEASED, slot, body->dev_id);
        need_drain = 1;
    }
    spin_unlock_irqrestore(&device_lock, irq);

    if (need_drain)
        device_irq_drain_in_flight(slot);

    /* Tear down any MMIO mappings that outlived the closed claim handle. */
    device_unmap_all_vmas(object);
}

static void device_object_destroy(object_header_t *object)
{
    device_body_t *body = object_body(object);
    uint32_t irq;

    if (!body || body->dev_id == 0 || body->dev_id > DEVICE_MAX)
        return;

    spin_lock_irqsave(&device_lock, &irq);
    device_slot_t *slot = &device_slots[body->dev_id - 1];
    if (slot->claim_object == object)
        slot->claim_object = NULL;
    if (slot->object == object)
        slot->object = NULL;
    spin_unlock_irqrestore(&device_lock, irq);
}

/* ------------------------------------------------------------------ */
/* Dynamic registration & removal                                      */
/* ------------------------------------------------------------------ */

static int publish_slot_object(uint32_t slot_idx)
{
    object_security_t security;
    device_slot_t snapshot;
    uint32_t irq;

    /*
     * Kernel-owned device node.  The default matches the device policy's
     * wildcard rule: readable/writable only by the driver manager's private
     * group, never by a shared group 0.  init refines class nodes (block,
     * net, input, ...) at boot; a node published later keeps this default,
     * which still lets drvmgr claim it and hand the capability to a driver.
     */
    object_security_init(&security, 0, MUPIX_GID_SVC_DRVMGR, 0660);

    object_header_t *obj =
        object_create(&device_object_type, sizeof(device_body_t), &security);
    if (!obj)
        return -ENOMEM;

    spin_lock_irqsave(&device_lock, &irq);
    device_slot_t *slot = &device_slots[slot_idx];
    if (!slot->active || slot->published)
    {
        spin_unlock_irqrestore(&device_lock, irq);
        object_dereference(obj);
        return 0;
    }
    fill_body_from_slot((device_body_t *)object_body(obj), slot,
                        slot_idx + 1u, 0, 0);
    snapshot = *slot;
    slot->object = obj;
    slot->published = 1;
    spin_unlock_irqrestore(&device_lock, irq);

    if (object_insert(obj, device_directory, snapshot.name) != OBJ_OK)
    {
        spin_lock_irqsave(&device_lock, &irq);
        if (slot->object == obj)
        {
            slot->object = NULL;
            slot->published = 0;
        }
        spin_unlock_irqrestore(&device_lock, irq);
        object_dereference(obj);
        return -EEXIST;
    }

    device_print(&snapshot, slot_idx + 1u);
    return 0;
}

int device_register_ex(const device_desc_t *desc, uint32_t *out_dev_id,
                       uint32_t *out_dev_gen)
{
    uint32_t irq;
    int chosen = -1;
    uint32_t dev_id = 0;
    uint32_t dev_gen = 0;
    int need_publish = 0;

    if (!desc || !device_name_valid(desc->name))
        return -EINVAL;

    spin_lock_irqsave(&device_lock, &irq);

    for (uint32_t i = 0; i < DEVICE_MAX; i++)
    {
        if (!device_slots[i].active)
        {
            if (chosen < 0)
                chosen = (int)i;
            continue;
        }
        if (strcmp(device_slots[i].name, desc->name) == 0)
        {
            spin_unlock_irqrestore(&device_lock, irq);
            return -EEXIST;
        }
        if (desc->bus_type != DEVICE_BUS_NONE &&
            device_slots[i].bus_type == desc->bus_type &&
            device_slots[i].bus_addr == desc->bus_addr)
        {
            spin_unlock_irqrestore(&device_lock, irq);
            return -EEXIST;
        }
    }

    if (chosen < 0)
    {
        spin_unlock_irqrestore(&device_lock, irq);
        return -ENOSPC;
    }

    device_slot_t *slot = &device_slots[chosen];
    dev_gen = bump_gen(slot->dev_gen);
    dev_id = (uint32_t)chosen + 1u;

    slot->active = 1;
    slot->published = 0;
    slot->dev_gen = dev_gen;
    slot->state = DEVICE_STATE_UNBOUND;
    slot->owner_kind = DEVICE_OWNER_NONE;
    slot->owner_pid = 0;
    slot->owner_gen = bump_gen(slot->owner_gen);

    copy_name(slot->name, sizeof(slot->name), desc->name);
    slot->kind = desc->kind;
    slot->bus_type = desc->bus_type;
    slot->vendor_id = desc->vendor_id;
    slot->device_id = desc->device_id;
    slot->class_code = desc->class_code;
    slot->bus_addr = desc->bus_addr;
    slot->mmio_base = desc->mmio_base;
    slot->mmio_size = desc->mmio_size;
    slot->io_base = desc->io_base;
    slot->io_size = desc->io_size;
    slot->irq = desc->irq;
    slot->flags = desc->flags;
    slot->object = NULL;
    slot->claim_object = NULL;

    slot->irq_enabled = 0;
    slot->irq_masked = 0;
    slot->irq_pending = 0;
    slot->irq_in_flight = 0;
    slot->irq_waiters = (wait_queue_t)WAIT_QUEUE_INIT;

    slot->dma_limit = (desc->flags & DEVICE_FLAG_NO_DMA)
                          ? 0u
                          : (desc->dma_limit ? desc->dma_limit
                                             : DEVICE_DEFAULT_DMA_LIMIT);
    slot->dma_allocated_bytes = 0;
    slot->dma_active_count = 0;
    slot->dma_quiesced = 0;
    slot->quarantined = 0;
    slot->last_quiesced_dev_gen = 0;
    slot->last_quiesced_owner_gen = 0;

    device_emit_event_locked(DEVICE_EVENT_ADDED, slot, dev_id);
    need_publish = (device_directory != NULL);
    spin_unlock_irqrestore(&device_lock, irq);

    if (need_publish)
    {
        const int rc = publish_slot_object((uint32_t)chosen);
        if (rc < 0)
        {
            spin_lock_irqsave(&device_lock, &irq);
            if (slot->active && slot->dev_gen == dev_gen)
            {
                slot->active = 0;
                slot->state = DEVICE_STATE_REMOVED;
            }
            spin_unlock_irqrestore(&device_lock, irq);
            return rc;
        }
    }

    if (out_dev_id)
        *out_dev_id = dev_id;
    if (out_dev_gen)
        *out_dev_gen = dev_gen;
    return 0;
}

int device_register(const device_desc_t *desc)
{
    return device_register_ex(desc, NULL, NULL);
}

int device_register_kernel(const device_desc_t *desc)
{
    /* Early boot only. Hotplug must use the generation-aware API. */
    if (device_directory)
        return -EBUSY;
    uint32_t id, gen;
    int rc = device_register_ex(desc, &id, &gen);
    if (rc < 0)
        return rc;
    rc = device_kernel_claim(id, gen, NULL);
    if (rc < 0)
        device_unregister(id, gen);
    return rc;
}

int device_unregister(uint32_t dev_id, uint32_t expected_gen)
{
    object_header_t *old_obj = NULL;
    object_header_t *old_claim = NULL;
    uint32_t irq;

    if (dev_id == 0 || dev_id > DEVICE_MAX || expected_gen == 0)
        return -EINVAL;

    spin_lock_irqsave(&device_lock, &irq);
    device_slot_t *slot = &device_slots[dev_id - 1u];
    if (!slot->active || slot->dev_gen != expected_gen)
    {
        spin_unlock_irqrestore(&device_lock, irq);
        return -ENODEV;
    }

    device_irq_silence_locked(slot);
    device_finalize_dma_locked(slot, 0);

    slot->active = 0;
    slot->published = 0;
    slot->state = DEVICE_STATE_REMOVED;
    slot->owner_kind = DEVICE_OWNER_NONE;
    slot->owner_pid = 0;
    slot->owner_gen = bump_gen(slot->owner_gen);

    if (slot->object)
    {
        device_body_t *b = object_body(slot->object);
        if (b)
            b->revoked = 1;
        old_obj = slot->object;
        slot->object = NULL;
    }
    if (slot->claim_object)
    {
        device_body_t *cb = object_body(slot->claim_object);
        if (cb)
            cb->revoked = 1;
        if (object_try_reference(slot->claim_object))
            old_claim = slot->claim_object;
        slot->claim_object = NULL;
    }

    device_emit_event_locked(DEVICE_EVENT_REMOVED, slot, dev_id);
    spin_unlock_irqrestore(&device_lock, irq);

    device_irq_drain_in_flight(slot);

    if (old_claim)
    {
        device_unmap_all_vmas(old_claim);
        object_dereference(old_claim);
    }

    if (old_obj)
    {
        object_remove(old_obj);
        object_dereference(old_obj);
    }
    return 0;
}

int device_unregister_by_name(const char *name)
{
    uint32_t dev_id = 0;
    uint32_t dev_gen = 0;
    uint32_t irq;

    if (!device_name_valid(name))
        return -EINVAL;

    spin_lock_irqsave(&device_lock, &irq);
    for (uint32_t i = 0; i < DEVICE_MAX; i++)
    {
        if (device_slots[i].active &&
            strcmp(device_slots[i].name, name) == 0)
        {
            dev_id = i + 1u;
            dev_gen = device_slots[i].dev_gen;
            break;
        }
    }
    spin_unlock_irqrestore(&device_lock, irq);

    if (dev_id == 0)
        return -ENOENT;
    return device_unregister(dev_id, dev_gen);
}

int device_init(void)
{
    object_security_t security;

    if (device_directory)
        return 0;

    /* A searchable, listable namespace directory owned by the kernel. */
    object_security_init(&security, 0, 0, 0755);

    device_directory = object_directory_create(&security);
    if (!device_directory)
        return -1;

    if (object_insert(device_directory, object_root(), "devices") != OBJ_OK)
    {
        object_dereference(device_directory);
        device_directory = NULL;
        return -1;
    }

#ifdef CONFIG_DRIVER_TEST
    /* No register windows. One SDK binding and one free DMA test device. */
    const device_desc_t test_bus[] = {
        { .name = "test-null", .bus_type = DEVICE_BUS_VIRTUAL, .bus_addr = 1,
          .vendor_id = 0xdead, .device_id = 1, .flags = DEVICE_FLAG_NO_DMA },
        { .name = "test-dma", .bus_type = DEVICE_BUS_VIRTUAL, .bus_addr = 2 },
    };
    for (size_t i = 0; i < sizeof(test_bus) / sizeof(test_bus[0]); ++i)
        if (device_register(&test_bus[i]) < 0)
            return -1;
#endif

    for (uint32_t i = 0; i < DEVICE_MAX; i++)
    {
        if (device_slots[i].active && !device_slots[i].published)
            (void)publish_slot_object(i);
    }

    return 0;
}

/* ------------------------------------------------------------------ */
/* Discovery, single-owner claim, release & revocation                 */
/* ------------------------------------------------------------------ */

int device_exists(uint32_t bus_type, uint64_t bus_addr)
{
    uint32_t irq;
    int found = 0;

    if (bus_type == DEVICE_BUS_NONE)
        return 0;

    spin_lock_irqsave(&device_lock, &irq);
    for (uint32_t i = 0; i < DEVICE_MAX; i++)
    {
        if (device_slots[i].active &&
            device_slots[i].bus_type == bus_type &&
            device_slots[i].bus_addr == bus_addr)
        {
            found = 1;
            break;
        }
    }
    spin_unlock_irqrestore(&device_lock, irq);
    return found;
}

int device_list(mupix_device_info_t *out, uint32_t max, uint64_t *seq_out)
{
    uint32_t count = 0;
    uint32_t irq;

    if (!out && max > 0)
        return -EINVAL;

    spin_lock_irqsave(&device_lock, &irq);
    if (seq_out)
        *seq_out = device_event_seq;
    for (uint32_t i = 0; i < DEVICE_MAX && count < max; i++)
    {
        if (!device_slots[i].active)
            continue;
        fill_info_from_slot(&out[count], &device_slots[i], i + 1u);
        count++;
    }
    spin_unlock_irqrestore(&device_lock, irq);
    return (int)count;
}

int device_poll_event(uint64_t *after_seq_inout, mupix_device_event_t *out)
{
    uint32_t irq;
    int rc = 0;

    if (!after_seq_inout || !out)
        return -EINVAL;

    spin_lock_irqsave(&device_lock, &irq);
    const uint64_t after = *after_seq_inout;
    const uint64_t latest = device_event_seq;

    if (after >= latest)
    {
        rc = -EAGAIN;
    }
    else if (latest - after > DEVICE_EVENT_RING_CAP)
    {
        /* Ring wrapped past caller's cursor: caller must resync via list(). */
        rc = -ERANGE;
    }
    else
    {
        const uint64_t next_seq = after + 1u;
        *out = device_events[(uint32_t)((next_seq - 1u) % DEVICE_EVENT_RING_CAP)];
        *after_seq_inout = next_seq;
        rc = 0;
    }
    spin_unlock_irqrestore(&device_lock, irq);
    return rc;
}

/* ATA master and slave select different drives through the same ports.
 * Ownership cannot be split between drivers sharing a command block. */
static int device_busy_locked(const device_slot_t *slot)
{
    if (slot->owner_kind != DEVICE_OWNER_NONE)
        return 1;
    if (!slot->io_size)
        return 0;
    for (unsigned i = 0; i < DEVICE_MAX; ++i)
    {
        const device_slot_t *other = &device_slots[i];
        if (other->active && other->io_size &&
            other->owner_kind != DEVICE_OWNER_NONE &&
            slot->io_base < (uint64_t)other->io_base + other->io_size &&
            other->io_base < (uint64_t)slot->io_base + slot->io_size)
            return 1;
    }
    return 0;
}

int device_kernel_claim(uint32_t dev_id, uint32_t expected_gen,
                        uint32_t *out_owner_gen)
{
    uint32_t irq;

    if (dev_id == 0 || dev_id > DEVICE_MAX || expected_gen == 0)
        return -EINVAL;

    spin_lock_irqsave(&device_lock, &irq);
    device_slot_t *slot = &device_slots[dev_id - 1u];
    if (!slot->active || slot->dev_gen != expected_gen || slot->quarantined)
    {
        spin_unlock_irqrestore(&device_lock, irq);
        return -ENODEV;
    }
    if (device_busy_locked(slot))
    {
        spin_unlock_irqrestore(&device_lock, irq);
        return -EBUSY;
    }

    slot->owner_kind = DEVICE_OWNER_KERNEL;
    slot->owner_pid = 0;
    slot->state = DEVICE_STATE_CLAIMED;
    slot->owner_gen = bump_gen(slot->owner_gen);
    if (out_owner_gen)
        *out_owner_gen = slot->owner_gen;
    device_emit_event_locked(DEVICE_EVENT_CLAIMED, slot, dev_id);
    spin_unlock_irqrestore(&device_lock, irq);
    return 0;
}

int device_kernel_release(uint32_t dev_id, uint32_t expected_gen,
                          uint32_t owner_gen)
{
    uint32_t irq;

    if (dev_id == 0 || dev_id > DEVICE_MAX || expected_gen == 0)
        return -EINVAL;

    spin_lock_irqsave(&device_lock, &irq);
    device_slot_t *slot = &device_slots[dev_id - 1u];
    if (!slot->active || slot->dev_gen != expected_gen)
    {
        spin_unlock_irqrestore(&device_lock, irq);
        return -ENODEV;
    }
    if (slot->owner_kind != DEVICE_OWNER_KERNEL ||
        slot->owner_gen != owner_gen)
    {
        spin_unlock_irqrestore(&device_lock, irq);
        return -EINVAL;
    }

    slot->owner_kind = DEVICE_OWNER_NONE;
    slot->owner_pid = 0;
    slot->state = DEVICE_STATE_UNBOUND;
    slot->owner_gen = bump_gen(slot->owner_gen);
    device_emit_event_locked(DEVICE_EVENT_RELEASED, slot, dev_id);
    spin_unlock_irqrestore(&device_lock, irq);
    return 0;
}

int device_revoke(uint32_t dev_id, uint32_t expected_gen)
{
    object_header_t *old_claim = NULL;
    uint32_t irq;

    if (dev_id == 0 || dev_id > DEVICE_MAX || expected_gen == 0)
        return -EINVAL;

    spin_lock_irqsave(&device_lock, &irq);
    device_slot_t *slot = &device_slots[dev_id - 1u];
    if (!slot->active || slot->dev_gen != expected_gen)
    {
        spin_unlock_irqrestore(&device_lock, irq);
        return -ENODEV;
    }

    device_irq_silence_locked(slot);
    device_finalize_dma_locked(slot, 1);

    if (slot->claim_object)
    {
        device_body_t *cb = object_body(slot->claim_object);
        if (cb)
            cb->revoked = 1;
        if (object_try_reference(slot->claim_object))
            old_claim = slot->claim_object;
        slot->claim_object = NULL;
    }
    slot->owner_kind = DEVICE_OWNER_NONE;
    slot->owner_pid = 0;
    slot->state = slot->quarantined ? DEVICE_STATE_QUARANTINED
                                    : DEVICE_STATE_UNBOUND;
    slot->owner_gen = bump_gen(slot->owner_gen);
    device_emit_event_locked(DEVICE_EVENT_REVOKED, slot, dev_id);
    spin_unlock_irqrestore(&device_lock, irq);

    device_irq_drain_in_flight(slot);

    if (old_claim)
    {
        device_unmap_all_vmas(old_claim);
        object_dereference(old_claim);
    }
    return 0;
}

int device_claim(uint32_t dev_id, uint32_t expected_gen, uint32_t access,
                 uint32_t *out_owner_gen)
{
    task_t *cur = task_get_current();
    object_security_t security;
    cred_t *cred;
    uint32_t owner_gen = 0;
    uint32_t irq;
    int fd;

    if (!cur || !cur->proc)
        return -ESRCH;

    cred = cred_current_get();
    if (!cred)
        return -ESRCH;

    /* Auth-A A7-01: claiming a device is a capability, not an identity. */
    if (!cred_has_cap(cred, CAP_DEVICE_CLAIM))
    {
        cred_put(cred);
        klog_audit(LOG_EVENT_AUTH_DENIED, -EPERM, "device",
                   "claim denied dev=%u (no CAP_DEVICE_CLAIM)", dev_id);
        return -EPERM;
    }

    if (dev_id == 0 || dev_id > DEVICE_MAX || expected_gen == 0)
    {
        cred_put(cred);
        return -EINVAL;
    }
    if (access == 0)
    {
        cred_put(cred);
        return -EACCES;
    }

    /*
     * The published /devices node must also grant W to this credential
     * (handle right AND object DAC).  A device with no published node is
     * claimable by the capability alone.
     */
    object_header_t *node = NULL;
    spin_lock_irqsave(&device_lock, &irq);
    {
        device_slot_t *s = &device_slots[dev_id - 1u];
        if (s->object && object_try_reference(s->object))
            node = s->object;
    }
    spin_unlock_irqrestore(&device_lock, irq);

    if (node)
    {
        const int rc = security_check(cred, &node->security, R_WRITE, 0u, 1);

        object_dereference(node);
        if (rc < 0)
        {
            cred_put(cred);
            klog_audit(LOG_EVENT_AUTH_DENIED, -EACCES, "device",
                       "claim denied dev=%u (node DAC)", dev_id);
            return -EACCES;
        }
    }

    /* The claim capability belongs to the claiming credential. */
    object_security_init(&security, cred->euid, cred->egid, 0600);
    cred_put(cred);

    /* Allocate claim capability object BEFORE taking device_lock. */
    object_header_t *claim_obj =
        object_create(&device_object_type, sizeof(device_body_t), &security);
    if (!claim_obj)
        return -ENOMEM;

    spin_lock_irqsave(&device_lock, &irq);
    device_slot_t *slot = &device_slots[dev_id - 1u];
    if (!slot->active || slot->dev_gen != expected_gen || slot->quarantined)
    {
        spin_unlock_irqrestore(&device_lock, irq);
        object_dereference(claim_obj);
        return -ENODEV;
    }
    if (device_busy_locked(slot))
    {
        spin_unlock_irqrestore(&device_lock, irq);
        object_dereference(claim_obj);
        return -EBUSY;
    }

    owner_gen = bump_gen(slot->owner_gen);
    slot->owner_kind = DEVICE_OWNER_USER;
    slot->owner_pid = cur->proc->pid;
    slot->owner_gen = owner_gen;
    slot->state = DEVICE_STATE_CLAIMED;
    slot->claim_object = claim_obj;
    slot->irq_enabled = 0;
    slot->irq_masked = 0;
    slot->irq_pending = 0;
    slot->dma_allocated_bytes = 0;
    slot->dma_active_count = 0;
    slot->dma_quiesced = 0;

    fill_body_from_slot((device_body_t *)object_body(claim_obj), slot,
                        dev_id, 1, owner_gen);
    device_emit_event_locked(DEVICE_EVENT_CLAIMED, slot, dev_id);
    spin_unlock_irqrestore(&device_lock, irq);

    fd = fd_install_object(claim_obj, access & OBJECT_ACCESS_ALL);
    if (fd < 0)
    {
        /* Roll back ownership if the caller's descriptor table is full. */
        spin_lock_irqsave(&device_lock, &irq);
        if (slot->active && slot->dev_gen == expected_gen &&
            slot->owner_gen == owner_gen)
        {
            slot->owner_kind = DEVICE_OWNER_NONE;
            slot->owner_pid = 0;
            slot->state = DEVICE_STATE_UNBOUND;
            slot->owner_gen = bump_gen(slot->owner_gen);
            slot->claim_object = NULL;
            device_emit_event_locked(DEVICE_EVENT_RELEASED, slot, dev_id);
        }
        spin_unlock_irqrestore(&device_lock, irq);
        object_dereference(claim_obj);
        return fd;
    }

    if (out_owner_gen)
        *out_owner_gen = owner_gen;
    klog_audit(LOG_EVENT_DEV_CLAIM, 0, "device",
               "claimed dev=%u owner_gen=%u pid=%u", dev_id, owner_gen,
               cur->proc->pid);
    return fd;
}

/* Record @proc as holding a live MMIO mapping to @dev.  Caller holds device_lock. */
static int device_mmio_track_proc_locked(device_body_t *dev, process_t *proc)
{
    int free_idx = -1;

    for (uint32_t i = 0; i < DEVICE_MMIO_PROCS_MAX; i++)
    {
        if (dev->mmio_procs[i] == proc)
        {
            dev->mmio_counts[i]++;
            return 0;
        }
        if (dev->mmio_procs[i] == NULL && free_idx < 0)
            free_idx = (int)i;
    }
    if (free_idx < 0)
        return -EBUSY;
    dev->mmio_procs[free_idx] = proc;
    dev->mmio_counts[free_idx] = 1;
    return 0;
}

void device_mmio_on_vma_release(object_header_t *object, process_t *proc)
{
    device_body_t *dev;
    uint32_t irq;

    if (!object || !proc || object->type != &device_object_type)
        return;

    dev = object_body(object);
    if (!dev)
        return;

    spin_lock_irqsave(&device_lock, &irq);
    for (uint32_t i = 0; i < DEVICE_MMIO_PROCS_MAX; i++)
    {
        if (dev->mmio_procs[i] == proc)
        {
            if (dev->mmio_counts[i] > 1)
            {
                dev->mmio_counts[i]--;
            }
            else
            {
                dev->mmio_procs[i] = NULL;
                dev->mmio_counts[i] = 0;
            }
            break;
        }
    }
    spin_unlock_irqrestore(&device_lock, irq);
}

/* Unmap all VMA_KIND_DEVICE mappings belonging to @object in @proc (with SMP TLB shootdown). */
static void device_unmap_vmas_proc(process_t *proc, object_header_t *object)
{
    if (!proc || !object)
        return;

    for (;;)
    {
        vma_t *removed = NULL;
        uintptr_t start = 0;
        uintptr_t end = 0;

        spin_lock(&proc->mm_lock);
        for (vma_t *n = proc->vmas; n; n = n->next)
        {
            if (n->kind == VMA_KIND_DEVICE && n->object == object)
            {
                start = n->start;
                end = n->end;
                break;
            }
        }
        if (start != 0 && end > start)
        {
            if (vma_remove_range(&proc->vmas, start, end, &removed) == 0)
            {
                const phys_addr_t dir =
                    proc->page_dir ? proc->page_dir : paging_current_dir_phys();
                paging_user_unmap_range(dir, start, end - start);
            }
        }
        spin_unlock(&proc->mm_lock);

        if (!removed)
            break;

        for (vma_t *r = removed; r; r = r->next)
        {
            if (r->object)
                object_dereference(r->object);
        }
        vma_destroy_all(removed);
    }
}

/*
 * Unmap all VMA_KIND_DEVICE mappings of @object across every process that
 * mapped it.  Caller must NOT hold device_lock or any proc->mm_lock, and must
 * hold a reference keeping @object alive for the duration of the call.
 */
static void device_unmap_all_vmas(object_header_t *object)
{
    device_body_t *dev;
    process_t *targets[DEVICE_MMIO_PROCS_MAX];
    uint32_t target_count = 0;
    uint32_t irq;

    if (!object || object->type != &device_object_type)
        return;

    dev = object_body(object);
    if (!dev)
        return;

    spin_lock_irqsave(&device_lock, &irq);
    for (uint32_t i = 0; i < DEVICE_MMIO_PROCS_MAX; i++)
    {
        process_t *p = dev->mmio_procs[i];
        if (!p)
            continue;
        dev->mmio_procs[i] = NULL;
        dev->mmio_counts[i] = 0;
        if (process_try_reference(p))
            targets[target_count++] = p;
    }
    spin_unlock_irqrestore(&device_lock, irq);

    for (uint32_t i = 0; i < target_count; i++)
    {
        device_unmap_vmas_proc(targets[i], object);
        process_dereference(targets[i]);
    }
}

static object_header_t *device_from_fd(int fd, uint32_t access, int *err_out)
{
    object_header_t *object = NULL;
    int rc = fd_get_object_err(fd, access, &object);

    if (rc < 0)
    {
        if (err_out)
            *err_out = rc;
        return NULL;
    }
    if (object->type != &device_object_type)
    {
        object_dereference(object);
        if (err_out)
            *err_out = -EINVAL;
        return NULL;
    }
    return object;
}

int device_release(int dev_fd)
{
    int err = 0;
    object_header_t *object = device_from_fd(dev_fd, 0, &err);
    device_body_t *body;
    uint32_t irq;

    if (!object)
        return err;

    body = object_body(object);
    if (!body || !body->is_claim || body->dev_id == 0 ||
        body->dev_id > DEVICE_MAX)
    {
        object_dereference(object);
        return -EINVAL;
    }

    /*
     * Mark capability revoked under device_lock FIRST so no concurrent
     * device_mmio_map() can install a new VMA after we tear down existing ones.
     */
    spin_lock_irqsave(&device_lock, &irq);
    body->revoked = 1;
    device_slot_t *slot = &device_slots[body->dev_id - 1u];
    if (slot->claim_object == object)
        slot->claim_object = NULL;
    int need_drain = 0;
    const uint32_t released_dev = body->dev_id;
    const uint32_t released_gen = body->owner_gen;
    if (slot->active && slot->dev_gen == body->dev_gen &&
        slot->owner_kind == DEVICE_OWNER_USER &&
        slot->owner_gen == body->owner_gen)
    {
        device_irq_silence_locked(slot);
        device_finalize_dma_locked(slot, 1);
        slot->owner_kind = DEVICE_OWNER_NONE;
        slot->owner_pid = 0;
        slot->state = slot->quarantined ? DEVICE_STATE_QUARANTINED
                                        : DEVICE_STATE_UNBOUND;
        slot->owner_gen = bump_gen(slot->owner_gen);
        device_emit_event_locked(DEVICE_EVENT_RELEASED, slot, body->dev_id);
        need_drain = 1;
    }
    spin_unlock_irqrestore(&device_lock, irq);

    if (need_drain)
    {
        klog_audit(LOG_EVENT_DEV_RELEASE, 0, "device",
                   "released dev=%u owner_gen=%u", released_dev,
                   released_gen);
        device_irq_drain_in_flight(slot);
    }
    (void)released_dev;
    (void)released_gen;

    /* Revoke MMIO mappings immediately across all mapper processes (SMP TLB). */
    device_unmap_all_vmas(object);

    object_dereference(object);
    return 0;
}

int device_open(const char *name, uint32_t access)
{
    if (!device_name_valid(name))
        return -EINVAL;
    if (access == 0)
        return -EACCES;
    if (!device_directory)
        return -ENODEV;

    return fd_open_object_at(device_directory, name, access);
}

/* Kind name -> DEVICE_KIND_*, or -1 for an unknown class string. */
static int device_kind_from_name(const char *name)
{
    static const struct
    {
        const char *name;
        uint32_t kind;
    } kinds[] = {
        { "other", DEVICE_KIND_OTHER }, { "block", DEVICE_KIND_BLOCK },
        { "net", DEVICE_KIND_NET },     { "gpu", DEVICE_KIND_GPU },
        { "input", DEVICE_KIND_INPUT }, { "audio", DEVICE_KIND_AUDIO },
        { "usb", DEVICE_KIND_USB },
    };

    for (size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++)
        if (strcmp(name, kinds[i].name) == 0)
            return (int)kinds[i].kind;
    return -1;
}

/*
 * Init device policy (Auth-A A10, /etc/mupix/devices.policy): apply an
 * owner/group/mode to every published /devices node whose name or kind
 * class matches, or to all with "*".  The policy runs before any service
 * opens a device, so no handle grant exists to invalidate; new opens
 * compute their grant from the updated descriptor.
 */
int device_set_security(const char *match, uid_t uid, gid_t gid, uint32_t mode)
{
    cred_t *cred;
    uint32_t irq;
    uint32_t matched = 0;
    acl_t *released[DEVICE_MAX];
    uint32_t released_count = 0;
    int kind = -1;

    if (!match || !*match)
        return -EINVAL;
    if (strcmp(match, "*") != 0)
    {
        kind = device_kind_from_name(match);
        if (kind < 0 && !device_name_valid(match))
            return -EINVAL;
    }

    cred = cred_current_get();
    if (!cred)
        return -ESRCH;
    if (!cred_has_cap(cred, CAP_DEVICE_CLAIM))
    {
        cred_put(cred);
        klog_audit(LOG_EVENT_AUTH_DENIED, -EPERM, "device",
                   "device policy change denied");
        return -EPERM;
    }
    cred_put(cred);

    spin_lock_irqsave(&device_lock, &irq);
    for (uint32_t i = 0; i < DEVICE_MAX; i++)
    {
        device_slot_t *slot = &device_slots[i];
        object_security_t *sec;

        if (!slot->active || !slot->published || !slot->object)
            continue;
        if (strcmp(match, "*") != 0 && kind >= 0 &&
            slot->kind != (uint32_t)kind)
            continue;
        if (strcmp(match, "*") != 0 && kind < 0 &&
            strcmp(slot->name, match) != 0)
            continue;

        sec = &slot->object->security;
        if (sec->acl && released_count < DEVICE_MAX)
            released[released_count++] = sec->acl;
        sec->acl = NULL;
        sec->owner_uid = uid;
        sec->owner_gid = gid;
        sec->mode = (uint16_t)(mode & 07777u);
        matched++;
    }
    spin_unlock_irqrestore(&device_lock, irq);

    for (uint32_t i = 0; i < released_count; i++)
        acl_put(released[i]);

    if (matched == 0)
        return -ENOENT;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Access verification for MMIO and I/O port syscalls                  */
/* ------------------------------------------------------------------ */

/* Namespace handles allow inspection only. Never grant register access
 * or an IRQ subscription without a live, generation-matched claim. */
static int device_access_locked(const device_body_t *dev, const device_slot_t *slot)
{
    if (dev->revoked || !slot->active || slot->dev_gen != dev->dev_gen ||
        slot->quarantined)
        return -ENODEV;
    if (!dev->is_claim)
        return slot->owner_kind == DEVICE_OWNER_NONE ? -EACCES : -EBUSY;
    if (slot->owner_kind != DEVICE_OWNER_USER || slot->owner_gen != dev->owner_gen)
        return -ENODEV;
    return 0;
}

static int device_access_check(const device_body_t *dev)
{
    uint32_t irq;
    if (!dev->dev_id || dev->dev_id > DEVICE_MAX)
        return -ENODEV;
    spin_lock_irqsave(&device_lock, &irq);
    int rc = device_access_locked(dev, &device_slots[dev->dev_id - 1u]);
    spin_unlock_irqrestore(&device_lock, irq);
    return rc;
}

/*
 * Read-only inspection of the device's own, kernel-validated resources (for
 * example its PCI configuration space): a namespace handle with READ access
 * is enough, no exclusive claim.  The slot must still be live and
 * generation-matched, and a quarantined device stays inaccessible.
 * Anything that can control the device (MMIO, port I/O, IRQ) keeps using
 * device_access_check() and therefore a live claim.
 */
static int device_inspect_locked(const device_body_t *dev,
                                 const device_slot_t *slot)
{
    if (dev->revoked || !slot->active || slot->dev_gen != dev->dev_gen ||
        slot->quarantined)
        return -ENODEV;
    return 0;
}

static int device_inspect_check(const device_body_t *dev)
{
    uint32_t irq;
    if (!dev->dev_id || dev->dev_id > DEVICE_MAX)
        return -ENODEV;
    spin_lock_irqsave(&device_lock, &irq);
    const int rc = device_inspect_locked(dev, &device_slots[dev->dev_id - 1u]);
    spin_unlock_irqrestore(&device_lock, irq);
    return rc;
}

int device_mmio_map(int dev_fd, uintptr_t vaddr)
{
    process_t *self = current_proc();
    int err = 0;
    object_header_t *object =
        device_from_fd(dev_fd, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &err);
    device_body_t *dev;
    phys_addr_t base;
    size_t len;
    int rc;

    if (!self || !object)
    {
        object_dereference(object);
        return object ? -EINVAL : (err == -EACCES ? -EACCES : -EINVAL);
    }

    dev = object_body(object);
    if (!dev)
    {
        object_dereference(object);
        return -EINVAL;
    }

    rc = device_access_check(dev);
    if (rc < 0)
    {
        object_dereference(object);
        return rc;
    }

    if (dev->mmio_size == 0)
    {
        object_dereference(object);
        return -ENODEV;
    }

    base = dev->mmio_base & ~(phys_addr_t)(DEVICE_PAGE_SIZE - 1);
    len = dev->mmio_size + (size_t)(dev->mmio_base - base);
    if (len < dev->mmio_size)
    {
        object_dereference(object);
        return -EINVAL;
    }
    len = (len + DEVICE_PAGE_SIZE - 1) & ~(size_t)(DEVICE_PAGE_SIZE - 1);
    if (len == 0)
    {
        object_dereference(object);
        return -EINVAL;
    }

    if (!device_mmio_area_ok(vaddr, len, DEVICE_MMIO_AREA_BASE,
                             DEVICE_MMIO_AREA_SIZE))
    {
        object_dereference(object);
        return -EINVAL;
    }

    spin_lock(&self->mm_lock);

    if (vma_find_overlap(self->vmas, vaddr, vaddr + len) ||
        !paging_user_range_free(vaddr, len))
    {
        spin_unlock(&self->mm_lock);
        object_dereference(object);
        return -EINVAL;
    }

    for (size_t off = 0; off < len; off += DEVICE_PAGE_SIZE)
    {
        const uintptr_t va = vaddr + off;
        const phys_addr_t pa = base + off;
        int map_rc;

#if defined(__i386__)
        map_rc = map_page((uint32_t)va, (uint32_t)pa,
                          PAGING_PAGE_PRESENT | PAGING_PAGE_RW |
                              PAGING_PAGE_USER | PAGING_PAGE_PCD);
#elif defined(__x86_64__)
        map_rc = map_user_page((uint64_t)va, (uint64_t)pa,
                               PAGING_PAGE_R | PAGING_PAGE_W |
                                   PAGING_PAGE_UNCACHED);
#else
        map_rc = map_user_page((uint64_t)va, (uint64_t)pa,
                               PAGING_PAGE_R | PAGING_PAGE_W);
#endif
        if (map_rc < 0)
        {
            if (off > 0)
                paging_user_unmap_range(self->page_dir ? self->page_dir
                                                       : paging_current_dir_phys(),
                                        vaddr, off);
            spin_unlock(&self->mm_lock);
            object_dereference(object);
            return -ENOMEM;
        }
    }

    object_reference(object);
    if (vma_add(&self->vmas, vaddr, vaddr + len,
                VMA_PROT_READ | VMA_PROT_WRITE, 0, VMA_KIND_DEVICE,
                object) < 0)
    {
        paging_user_unmap_range(self->page_dir ? self->page_dir
                                               : paging_current_dir_phys(),
                                vaddr, len);
        object_dereference(object);
        spin_unlock(&self->mm_lock);
        object_dereference(object);
        return -ENOMEM;
    }

    /*
     * Re-check ownership and register @self in dev->mmio_procs[] under
     * device_lock BEFORE dropping mm_lock.  Closes the TOCTOU window with
     * concurrent device_revoke() / device_unregister() / device_release().
     */
    {
        uint32_t irq;
        spin_lock_irqsave(&device_lock, &irq);
        rc = device_access_locked(dev, &device_slots[dev->dev_id - 1u]);
        if (rc == 0)
            rc = device_mmio_track_proc_locked(dev, self);
        spin_unlock_irqrestore(&device_lock, irq);
    }

    if (rc < 0)
    {
        vma_t *removed = NULL;
        if (vma_remove_range(&self->vmas, vaddr, vaddr + len, &removed) == 0)
            paging_user_unmap_range(self->page_dir ? self->page_dir
                                                   : paging_current_dir_phys(),
                                    vaddr, len);
        spin_unlock(&self->mm_lock);
        for (vma_t *r = removed; r; r = r->next)
        {
            if (r->object)
                object_dereference(r->object);
        }
        vma_destroy_all(removed);
        object_dereference(object);
        return rc;
    }

    spin_unlock(&self->mm_lock);
    object_dereference(object);
    return 0;
}

int device_io_in(int dev_fd, uint32_t port, uint32_t width)
{
    process_t *self = current_proc();
    int err = 0;
    object_header_t *object = device_from_fd(dev_fd, OBJECT_ACCESS_READ, &err);
    device_body_t *dev;
    int rc;

    if (!self || !object)
    {
        object_dereference(object);
        return -EINVAL;
    }
    dev = object_body(object);
    if (!dev)
    {
        object_dereference(object);
        return -EINVAL;
    }

    rc = device_access_check(dev);
    if (rc < 0)
    {
        object_dereference(object);
        return rc;
    }

#if !defined(__i386__) && !defined(__x86_64__)
    (void)port;
    (void)width;
    rc = -ENODEV;
#else
    if (!device_port_range_ok(port, width, dev->io_base, dev->io_size))
    {
        rc = -EINVAL;
    }
    else
    {
        switch (width)
        {
        case 1: rc = inb((uint16_t)port); break;
        case 2: rc = inw((uint16_t)port); break;
        case 4: rc = (int)inl((uint16_t)port); break;
        default: rc = -EINVAL; break;
        }
    }
#endif
    object_dereference(object);
    return rc;
}

int device_io_out(int dev_fd, uint32_t port, uint32_t value, uint32_t width)
{
    process_t *self = current_proc();
    int err = 0;
    object_header_t *object = device_from_fd(dev_fd, OBJECT_ACCESS_WRITE, &err);
    device_body_t *dev;
    int rc;

    if (!self || !object)
    {
        object_dereference(object);
        return -EINVAL;
    }
    dev = object_body(object);
    if (!dev)
    {
        object_dereference(object);
        return -EINVAL;
    }

    rc = device_access_check(dev);
    if (rc < 0)
    {
        object_dereference(object);
        return rc;
    }

#if !defined(__i386__) && !defined(__x86_64__)
    (void)port;
    (void)value;
    (void)width;
    rc = -ENODEV;
#else
    if (!device_port_range_ok(port, width, dev->io_base, dev->io_size))
    {
        rc = -EINVAL;
    }
    else
    {
        switch (width)
        {
        case 1: outb((uint16_t)port, (uint8_t)value); rc = 0; break;
        case 2: outw((uint16_t)port, (uint16_t)value); rc = 0; break;
        case 4: outl((uint16_t)port, value); rc = 0; break;
        default: rc = -EINVAL; break;
        }
    }
#endif
    object_dereference(object);
    return rc;
}

/* ------------------------------------------------------------------ */
/* IRQ delivery, silencing, shared-line protection & drain (0.7-E)     */
/* ------------------------------------------------------------------ */

static int device_irq_other_enabled_locked(uint32_t irq_num,
                                           const device_slot_t *exclude)
{
    if (irq_num == 0)
        return 0;
    for (uint32_t i = 0; i < DEVICE_MAX; i++)
    {
        const device_slot_t *s = &device_slots[i];
        if (s != exclude && s->active && s->irq == irq_num && s->irq_enabled)
            return 1;
    }
    return 0;
}

/* Silence @slot's IRQ and wake any blocked waiter with -ENODEV.  Holds device_lock. */
static void device_irq_silence_locked(device_slot_t *slot)
{
    if (slot->irq_enabled)
    {
        slot->irq_enabled = 0;
        if (slot->irq != 0 && !device_irq_other_enabled_locked(slot->irq, slot))
            arch_device_irq_disable(slot->irq);
    }
    slot->irq_masked = 1;
    slot->irq_pending = 0;

    sched_task_t *w;
    while ((w = sched_wq_pop(&slot->irq_waiters)) != NULL)
        sched_wake(w, -ENODEV);
}

/* Wait until any concurrent device_irq_dispatch() on another CPU finishes. */
static void device_irq_drain_in_flight(const device_slot_t *slot)
{
    while (__atomic_load_n(&slot->irq_in_flight, __ATOMIC_ACQUIRE) != 0)
        cpu_relax();
}

void device_irq_dispatch(uint32_t irq_num)
{
    sched_task_t *to_wake[DEVICE_MAX];
    device_slot_t *touched[DEVICE_MAX];
    uint32_t wake_count = 0;
    uint32_t touched_count = 0;
    uint32_t irq;

    if (irq_num == 0)
        return;

    spin_lock_irqsave(&device_lock, &irq);
    for (uint32_t i = 0; i < DEVICE_MAX; i++)
    {
        device_slot_t *slot = &device_slots[i];
        if (!slot->active || slot->irq != irq_num || !slot->irq_enabled ||
            slot->irq_masked)
            continue;

        slot->irq_pending++;
        __atomic_add_fetch(&slot->irq_in_flight, 1u, __ATOMIC_ACQ_REL);
        touched[touched_count++] = slot;

        sched_task_t *w;
        while (wake_count < DEVICE_MAX &&
               (w = sched_wq_pop(&slot->irq_waiters)) != NULL)
            to_wake[wake_count++] = w;
    }
    spin_unlock_irqrestore(&device_lock, irq);

    for (uint32_t i = 0; i < wake_count; i++)
        sched_wake(to_wake[i], 0);

    for (uint32_t i = 0; i < touched_count; i++)
        __atomic_sub_fetch(&touched[i]->irq_in_flight, 1u, __ATOMIC_RELEASE);
}

int device_irq_wait(int dev_fd, uint32_t timeout_ms, uint32_t *count_out)
{
    process_t *self = current_proc();
    int err = 0;
    object_header_t *object = device_from_fd(dev_fd, OBJECT_ACCESS_READ, &err);
    device_body_t *dev;
    uint32_t irq;

    if (!self || !object)
    {
        object_dereference(object);
        return object ? -EINVAL : err;
    }

    dev = object_body(object);
    if (!dev || dev->dev_id == 0 || dev->dev_id > DEVICE_MAX)
    {
        object_dereference(object);
        return -EINVAL;
    }

    /* Authority is checked before the device's IRQ presence is revealed:
     * an inspection handle learns nothing about the IRQ line. */
    uint32_t wait_ticks = 0;
    if (timeout_ms != 0 && timeout_ms != DEVICE_IRQ_WAIT_INFINITE)
    {
        const uint32_t sec = timeout_ms / 1000u;
        const uint32_t rem_ms = timeout_ms % 1000u;
        uint64_t ticks = 0;
        if (time_timespec_to_ticks((int64_t)sec,
                                   (int64_t)(rem_ms * 1000000u), &ticks) != 0)
        {
            object_dereference(object);
            return -EINVAL;
        }
        wait_ticks = ticks == 0 ? 1u : (uint32_t)ticks;
    }

    int rc = 0;
    for (;;)
    {
        spin_lock_irqsave(&device_lock, &irq);
        device_slot_t *slot = &device_slots[dev->dev_id - 1u];

        rc = device_access_locked(dev, slot);

        if (rc < 0)
        {
            spin_unlock_irqrestore(&device_lock, irq);
            break;
        }

        if (dev->irq == 0)
        {
            spin_unlock_irqrestore(&device_lock, irq);
            rc = -ENODEV;
            break;
        }

        /* Enable IRQ subscription lazily on first wait. */
        if (!slot->irq_enabled)
        {
            const int need_hw = !device_irq_other_enabled_locked(slot->irq, slot);
            slot->irq_enabled = 1;
            slot->irq_masked = 0;
            if (need_hw)
                arch_device_irq_enable(slot->irq);
        }

        if (slot->irq_pending > 0)
        {
            const uint32_t delivered = slot->irq_pending;
            slot->irq_pending = 0;
            /*
             * Mask further deliveries for this device until the driver clears
             * the hardware status register and calls device_irq_ack().
             * Other devices sharing the same physical IRQ line are unaffected.
             */
            slot->irq_masked = 1;
            spin_unlock_irqrestore(&device_lock, irq);
            if (count_out)
                *count_out = delivered;
            rc = 0;
            break;
        }

        if (timeout_ms == 0)
        {
            spin_unlock_irqrestore(&device_lock, irq);
            rc = -EAGAIN;
            break;
        }

        if (timeout_ms == DEVICE_IRQ_WAIT_INFINITE)
            sched_block_prepare(&slot->irq_waiters);
        else
            sched_block_timeout(&slot->irq_waiters, wait_ticks);

        spin_unlock_irqrestore(&device_lock, irq);

        const int wst = sched_block_finish();
        if (wst == -ENODEV || wst == -ETIMEDOUT)
        {
            rc = wst;
            break;
        }
    }

    object_dereference(object);
    return rc;
}

int device_irq_ack(int dev_fd)
{
    process_t *self = current_proc();
    int err = 0;
    object_header_t *object = device_from_fd(dev_fd, OBJECT_ACCESS_WRITE, &err);
    device_body_t *dev;
    uint32_t irq;
    int rc = 0;

    if (!self || !object)
    {
        object_dereference(object);
        return object ? -EINVAL : err;
    }

    dev = object_body(object);
    if (!dev || dev->dev_id == 0 || dev->dev_id > DEVICE_MAX)
    {
        object_dereference(object);
        return -EINVAL;
    }

    spin_lock_irqsave(&device_lock, &irq);
    device_slot_t *slot = &device_slots[dev->dev_id - 1u];
    rc = device_access_locked(dev, slot);

    if (rc == 0 && dev->irq == 0)
        rc = -ENODEV;

    if (rc == 0)
    {
        if (!slot->irq_enabled)
        {
            const int need_hw = !device_irq_other_enabled_locked(slot->irq, slot);
            slot->irq_enabled = 1;
            if (need_hw)
                arch_device_irq_enable(slot->irq);
        }
        slot->irq_masked = 0;
    }
    spin_unlock_irqrestore(&device_lock, irq);

    object_dereference(object);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Device-scoped DMA allocation, quiesce & quarantine (0.7-E)          */
/* ------------------------------------------------------------------ */

/*
 * Finalize DMA bookkeeping when a device loses ownership (release, revoke,
 * crash, or hot-unplug).  Caller holds device_lock.
 *
 * If DMA buffers remain live without an explicit device_dma_quiesce():
 *   - On IOMMU-less systems the device may still write into those physical
 *     frames, so we mark the device quarantined (out of service) and do NOT
 *     record last_quiesced_owner_gen — shm_destroy() will keep the frames
 *     out of the PMM free list.
 * If device_dma_quiesce() was called:
 *   - Record (dev_gen, owner_gen) as quiesced so shm_destroy() safely frees
 *     any remaining frames once the driver closes/unmaps them.
 */
static void device_finalize_dma_locked(device_slot_t *slot, int keep_active)
{
    if (slot->dma_active_count > 0)
    {
        if (slot->dma_quiesced)
        {
            slot->last_quiesced_dev_gen = slot->dev_gen;
            slot->last_quiesced_owner_gen = slot->owner_gen;
        }
        else
        {
            if (keep_active && !slot->quarantined)
            {
                slot->quarantined = 1;
                klog_audit(LOG_EVENT_DEV_QUARANTINE, -EBUSY, "device",
                           "dev=%u quarantined: unquiesced DMA",
                           (uint32_t)(slot - device_slots) + 1u);
            }
            slot->last_quiesced_dev_gen = 0;
            slot->last_quiesced_owner_gen = 0;
        }
    }
    slot->dma_allocated_bytes = 0;
    slot->dma_active_count = 0;
    slot->dma_quiesced = 0;
}

int device_dma_on_buffer_release(uint32_t dev_id, uint32_t dev_gen,
                                 uint32_t owner_gen, size_t size)
{
    process_t *cur = current_proc();
    uint32_t irq;
    int quarantine = 1;
    int quarantined_device = 0;

    if (dev_id == 0 || dev_id > DEVICE_MAX || dev_gen == 0 || owner_gen == 0)
        return 0;

    spin_lock_irqsave(&device_lock, &irq);
    device_slot_t *slot = &device_slots[dev_id - 1u];

    if (slot->active && slot->dev_gen == dev_gen &&
        slot->owner_kind == DEVICE_OWNER_USER &&
        slot->owner_gen == owner_gen && !slot->quarantined)
    {
        if (slot->dma_quiesced ||
            (cur && cur->pid == slot->owner_pid && !cur->has_exited))
        {
            /* Explicitly quiesced, or freed by its live owning driver. */
            if (slot->dma_active_count > 0)
                slot->dma_active_count--;
            if (slot->dma_allocated_bytes >= (uint32_t)size)
                slot->dma_allocated_bytes -= (uint32_t)size;
            else
                slot->dma_allocated_bytes = 0;
            quarantine = 0;
        }
        else
        {
            /*
             * Owning driver is dead/being reaped without quiescing DMA, and
             * this DMA handle slot happened to close before the claim handle.
             * Quarantine both the device and these physical frames immediately.
             */
            slot->quarantined = 1;
            slot->state = DEVICE_STATE_QUARANTINED;
            quarantine = 1;
            quarantined_device = 1;
        }
    }
    else if (slot->last_quiesced_dev_gen == dev_gen &&
             slot->last_quiesced_owner_gen == owner_gen)
    {
        /* Owner explicitly quiesced DMA before releasing/closing. */
        quarantine = 0;
    }
    else
    {
        /* Unquiesced DMA outlived ownership/device: quarantine physical frames. */
        quarantine = 1;
    }

    spin_unlock_irqrestore(&device_lock, irq);
    if (quarantined_device)
        klog_audit(LOG_EVENT_DEV_QUARANTINE, -EBUSY, "device",
                   "dev=%u quarantined: DMA outlived its owner", dev_id);
    return quarantine;
}

int device_dma_alloc(int dev_fd, size_t size, uint32_t flags)
{
    process_t *self = current_proc();
    int err = 0;
    object_header_t *object =
        device_from_fd(dev_fd, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &err);
    device_body_t *dev;
    object_header_t *dma_obj = NULL;
    uint32_t dev_id, dev_gen, owner_gen;
    size_t rounded;
    uint32_t irq;
    int rc;

    if (!self || !object)
    {
        object_dereference(object);
        return object ? -EINVAL : err;
    }
    if (flags != 0)
    {
        object_dereference(object);
        return -EINVAL;
    }

    dev = object_body(object);
    if (!dev || dev->dev_id == 0 || dev->dev_id > DEVICE_MAX)
    {
        object_dereference(object);
        return -EINVAL;
    }
    if (!dev->is_claim)
    {
        object_dereference(object);
        return -EACCES;
    }

    if (size == 0 || size > SHM_MAX_SIZE)
    {
        object_dereference(object);
        return -EINVAL;
    }
    rounded = (size + (DEVICE_PAGE_SIZE - 1)) & ~(size_t)(DEVICE_PAGE_SIZE - 1);
    if (rounded == 0 || rounded > SHM_MAX_SIZE)
    {
        object_dereference(object);
        return -EINVAL;
    }

    dev_id = dev->dev_id;
    dev_gen = dev->dev_gen;
    owner_gen = dev->owner_gen;

    /* Verify exclusive ownership and reserve per-device DMA quota atomically. */
    spin_lock_irqsave(&device_lock, &irq);
    device_slot_t *slot = &device_slots[dev_id - 1u];
    if (dev->revoked || !slot->active || slot->dev_gen != dev_gen ||
        slot->quarantined || slot->owner_kind != DEVICE_OWNER_USER ||
        slot->owner_gen != owner_gen)
    {
        spin_unlock_irqrestore(&device_lock, irq);
        object_dereference(object);
        return -ENODEV;
    }
    if ((slot->flags & DEVICE_FLAG_NO_DMA) || slot->dma_limit == 0)
    {
        spin_unlock_irqrestore(&device_lock, irq);
        object_dereference(object);
        return -EACCES;
    }
    if ((uint64_t)slot->dma_allocated_bytes + (uint64_t)rounded >
        (uint64_t)slot->dma_limit)
    {
        spin_unlock_irqrestore(&device_lock, irq);
        object_dereference(object);
        return -ENOMEM;
    }

    slot->owner_pid = self->pid;
    slot->dma_allocated_bytes += (uint32_t)rounded;
    slot->dma_active_count++;
    slot->dma_quiesced = 0;
    spin_unlock_irqrestore(&device_lock, irq);

    rc = dma_create_for_device(rounded, dev_id, dev_gen, owner_gen, &dma_obj);
    if (rc < 0)
    {
        spin_lock_irqsave(&device_lock, &irq);
        if (slot->active && slot->dev_gen == dev_gen &&
            slot->owner_kind == DEVICE_OWNER_USER &&
            slot->owner_gen == owner_gen)
        {
            if (slot->dma_active_count > 0)
                slot->dma_active_count--;
            if (slot->dma_allocated_bytes >= (uint32_t)rounded)
                slot->dma_allocated_bytes -= (uint32_t)rounded;
            else
                slot->dma_allocated_bytes = 0;
        }
        spin_unlock_irqrestore(&device_lock, irq);
        object_dereference(object);
        return rc;
    }

    int fd = fd_install_object(dma_obj, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE |
                                            OBJECT_ACCESS_TRANSFER);
    if (fd < 0)
    {
        /* shm_destroy() calls device_dma_on_buffer_release() to roll back quota. */
        object_dereference(dma_obj);
        object_dereference(object);
        return fd;
    }

    object_dereference(object);
    return fd;
}

int device_dma_quiesce(int dev_fd)
{
    process_t *self = current_proc();
    int err = 0;
    object_header_t *object = device_from_fd(dev_fd, OBJECT_ACCESS_WRITE, &err);
    device_body_t *dev;
    uint32_t irq;
    int rc = 0;

    if (!self || !object)
    {
        object_dereference(object);
        return object ? -EINVAL : err;
    }

    dev = object_body(object);
    if (!dev || !dev->is_claim || dev->dev_id == 0 || dev->dev_id > DEVICE_MAX)
    {
        object_dereference(object);
        return -EINVAL;
    }

    spin_lock_irqsave(&device_lock, &irq);
    device_slot_t *slot = &device_slots[dev->dev_id - 1u];
    if (dev->revoked || !slot->active || slot->dev_gen != dev->dev_gen ||
        slot->quarantined || slot->owner_kind != DEVICE_OWNER_USER ||
        slot->owner_gen != dev->owner_gen)
    {
        rc = -ENODEV;
    }
    else
    {
        slot->dma_quiesced = 1;
    }
    spin_unlock_irqrestore(&device_lock, irq);

    object_dereference(object);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Explicit MMIO unmap & per-handle device info query (0.7-E)          */
/* ------------------------------------------------------------------ */

int device_mmio_unmap(int dev_fd, uintptr_t vaddr)
{
    process_t *self = current_proc();
    int err = 0;
    object_header_t *object =
        device_from_fd(dev_fd, OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE, &err);
    device_body_t *dev;
    vma_t *removed = NULL;
    uintptr_t start = 0;
    uintptr_t end = 0;

    if (!self || !object)
    {
        object_dereference(object);
        return object ? -EINVAL : err;
    }
    if ((vaddr & (DEVICE_PAGE_SIZE - 1)) != 0 || vaddr == 0)
    {
        object_dereference(object);
        return -EINVAL;
    }

    dev = object_body(object);
    if (!dev)
    {
        object_dereference(object);
        return -EINVAL;
    }

    /*
     * Allow unmapping even if the device was just revoked so drivers can clean
     * up their virtual address space cleanly during shutdown.
     */
    spin_lock(&self->mm_lock);
    for (vma_t *n = self->vmas; n; n = n->next)
    {
        if (n->kind == VMA_KIND_DEVICE && n->object == object &&
            n->start == vaddr)
        {
            start = n->start;
            end = n->end;
            break;
        }
    }
    if (start != 0 && end > start)
    {
        if (vma_remove_range(&self->vmas, start, end, &removed) == 0)
        {
            paging_user_unmap_range(self->page_dir ? self->page_dir
                                                   : paging_current_dir_phys(),
                                    start, end - start);
            device_mmio_on_vma_release(object, self);
        }
    }
    spin_unlock(&self->mm_lock);

    if (!removed)
    {
        object_dereference(object);
        return -ENOENT;
    }

    for (vma_t *r = removed; r; r = r->next)
    {
        if (r->object)
            object_dereference(r->object);
    }
    vma_destroy_all(removed);
    object_dereference(object);
    return 0;
}

int device_get_info(int dev_fd, mupix_device_info_t *out)
{
    process_t *self = current_proc();
    int err = 0;
    object_header_t *object = device_from_fd(dev_fd, OBJECT_ACCESS_READ, &err);
    device_body_t *dev;
    uint32_t irq;
    int rc = 0;

    if (!self || !object || !out)
    {
        object_dereference(object);
        return object ? -EINVAL : err;
    }

    dev = object_body(object);
    if (!dev || dev->dev_id == 0 || dev->dev_id > DEVICE_MAX)
    {
        object_dereference(object);
        return -EINVAL;
    }

    spin_lock_irqsave(&device_lock, &irq);
    const device_slot_t *slot = &device_slots[dev->dev_id - 1u];
    if (dev->is_claim)
    {
        if (dev->revoked || !slot->active || slot->dev_gen != dev->dev_gen ||
            slot->quarantined)
        {
            rc = -ENODEV;
        }
        else if (slot->owner_kind != DEVICE_OWNER_USER ||
                 slot->owner_gen != dev->owner_gen)
        {
            rc = -ENODEV;
        }
        else
        {
            fill_info_from_slot(out, slot, dev->dev_id);
        }
    }
    else
    {
        /* Discovery/metadata is open to every holder of a namespace handle:
         * another process's claim does not hide the device's identity or
         * resources, only its operational control. */
        rc = device_inspect_locked(dev, slot);
        if (rc == 0)
            fill_info_from_slot(out, slot, dev->dev_id);
    }
    spin_unlock_irqrestore(&device_lock, irq);

    object_dereference(object);
    return rc;
}

int device_pci_read(int dev_fd, uint32_t offset, uint32_t width,
                    uint32_t *val_out)
{
    process_t *self = current_proc();
    int err = 0;
    object_header_t *object;
    device_body_t *dev;
    uint32_t val = 0;
    int rc;

    if (!self || !val_out || !device_pci_offset_ok(offset, width))
        return -EINVAL;

    object = device_from_fd(dev_fd, OBJECT_ACCESS_READ, &err);
    if (!object)
        return err;

    dev = object_body(object);
    if (!dev)
    {
        object_dereference(object);
        return -EINVAL;
    }

    rc = device_inspect_check(dev);
    if (rc < 0)
    {
        object_dereference(object);
        return rc;
    }

    if (dev->bus_type != DEVICE_BUS_PCI || (dev->bus_addr >> 32) != 0)
    {
        object_dereference(object);
        return -ENODEV;
    }

    const uint8_t bus = (uint8_t)((dev->bus_addr >> 16) & 0xFFu);
    const uint8_t slot = (uint8_t)((dev->bus_addr >> 8) & 0x1Fu);
    const uint8_t func = (uint8_t)(dev->bus_addr & 0x07u);

    if (arch_pci_config_read(bus, slot, func, (uint16_t)offset,
                             (uint8_t)width, &val) != 0)
    {
        object_dereference(object);
        return -EIO;
    }

    *val_out = val;
    object_dereference(object);
    return 0;
}
