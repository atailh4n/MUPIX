/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_VIRTIO_GPU_H
#define KERNEL_VIRTIO_GPU_H

#include <stdbool.h>
#include <stdint.h>

#include <kernel/virtio.h>

/*
 * Transport-independent virtio-gpu driver core.
 *
 * The control queue protocol (virtio-gpu spec, 5.7) is identical over
 * every transport: a request is a virtio_gpu_ctrl_hdr followed by
 * command-specific fields, and the response is a header followed by a
 * payload.  The architecture driver owns device discovery and the
 * transport handshake (virtio-pci on both architectures), then
 * instantiates this core with the small transport description below.
 *
 * The core brings up the 2D resource: it queries the display info,
 * allocates a contiguous framebuffer from the PMM, creates a 2D resource,
 * attaches the framebuffer as its backing, points scanout 0 at it and
 * registers the result with the generic framebuffer core (kernel/fb.h) and
 * the framebuffer text console (kernel/fb_console.h).  Flushes are
 * TRANSFER_TO_HOST_2D + RESOURCE_FLUSH for the damaged rectangle.
 *
 * One request is in flight at a time.  The request and the response live
 * in one PMM frame (request at offset 0, response at 2048), described by a
 * two-descriptor chain: request device-readable, response device-writable.
 * Every command is bounded-polled and its response type checked; a device
 * that stops answering is an error, never a hang.
 */

/*
 * Scanout geometry.  The device's reported display size wins (clamped to
 * these bounds and to free memory); the fallback is used when the device
 * reports nothing plausible.  32 bpp, pitch = width * 4.
 */
#define VIRTIO_GPU_DEFAULT_WIDTH  1024u
#define VIRTIO_GPU_DEFAULT_HEIGHT 768u
#define VIRTIO_GPU_MAX_WIDTH      4096u
#define VIRTIO_GPU_MAX_HEIGHT     4096u

/*
 * One instantiated transport, supplied by the arch driver after its
 * handshake and control-queue setup:
 *
 *   ctx      opaque pointer handed back to the callbacks
 *   queue    the control queue (queue 0), already set up and enabled
 *   notify   kick the device for one queue
 *   ack      acknowledge the device interrupt (optional)
 */
typedef struct virtio_gpu_transport
{
    void *ctx;

    virtio_queue_t *queue;

    void (*notify)(void *ctx, virtio_queue_t *q);
    void (*ack)(void *ctx);
} virtio_gpu_transport_t;

/*
 * virtio_gpu_init_transport - Bring up the 2D scanout on an initialized
 * transport
 *
 * Requires the PMM.  On success the framebuffer is active, the framebuffer
 * text console is drawing, "[OK] gpu: ..." is printed and the function
 * returns 0; on failure it prints one "[--]" line and returns -1.
 */
int virtio_gpu_init_transport(const virtio_gpu_transport_t *transport);

/* True once the scanout is set and the framebuffer console is drawing. */
bool virtio_gpu_active(void);

/*
 * virtio_gpu_flush - Tell the host that [x, x+w) x [y, y+h) changed
 *
 * Clipped to the screen.  This is the framebuffer console's damage hook:
 * it is called with the console lock held, so it never prints.  A no-op
 * when the driver is inactive.
 */
void virtio_gpu_flush(uint32_t x, uint32_t y, uint32_t w, uint32_t h);

#endif /* KERNEL_VIRTIO_GPU_H */
