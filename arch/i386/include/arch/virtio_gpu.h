/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_I386_VIRTIO_GPU_H
#define ARCH_I386_VIRTIO_GPU_H

#include <stdbool.h>
#include <stdint.h>

#include <kernel/virtio_gpu.h>

/*
 * virtio-gpu on i386: device discovery and the virtio-pci transport
 * instance.  The driver core itself (the control queue commands, the 2D
 * resource, the scanout and the flush hook) is shared in
 * kernel/gpu/virtio_gpu.c; see kernel/virtio_gpu.h for the geometry and the
 * transport description.
 *
 * The PCI BARs are mapped into the i386 device MMIO window
 * (arch/i386/kernel/mmio.c) through the arch/virtio_pci.h hooks.  Both
 * steps run after pci_init() and mmio_init(); the framebuffer itself is a
 * contiguous PMM run reached through the direct map, not a hardware
 * framebuffer BAR, so the flush hook copies damaged rectangles to the host.
 */

/*
 * virtio_gpu_probe - Find the virtio-gpu PCI function and map its BARs
 *
 * Call after pci_init() and mmio_init().  Prints one "[--]" line when no
 * usable device exists and returns -1; returns 0 otherwise.
 */
int virtio_gpu_probe(void);

/*
 * virtio_gpu_init - Set up the control queue, the scanout and the console
 *
 * Requires the PMM (and a successful virtio_gpu_probe()).  On success the
 * framebuffer is active, the framebuffer text console is drawing, and the
 * function returns 0; on failure it prints one "[--]" line and returns -1.
 */
int virtio_gpu_init(void);

#endif /* ARCH_I386_VIRTIO_GPU_H */
