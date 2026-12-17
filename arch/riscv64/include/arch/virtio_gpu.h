/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_VIRTIO_GPU_H
#define ARCH_VIRTIO_GPU_H

#include <stdbool.h>
#include <stdint.h>

#include <kernel/virtio_gpu.h>

/*
 * virtio-gpu on riscv64: device discovery and the virtio-pci transport
 * instance.  The driver core itself (the control queue commands, the 2D
 * resource, the scanout and the flush hook) is shared in
 * kernel/gpu/virtio_gpu.c; see kernel/virtio_gpu.h for the geometry and the
 * transport description.
 *
 * Bring-up is split in two because of the direct-map constraint on
 * riscv64: the PCI BARs must be mapped before pmm_init(), while the
 * framebuffer and the virtqueue rings need the PMM.
 */

/*
 * virtio_gpu_probe - Find the virtio-gpu PCI function and map its BARs
 *
 * Call after pci_init() and before pmm_init().  Prints one "[--]" line
 * when no usable device exists and returns -1; returns 0 otherwise.
 */
int virtio_gpu_probe(void);

/*
 * virtio_gpu_init - Set up the control queue, the scanout and the console
 *
 * Requires the PMM (and a successful virtio_gpu_probe()).  On success the
 * framebuffer is active, the framebuffer text console is drawing, and the
 * function returns 0; on failure it prints one "[--]" line, leaves the
 * console on SBI and returns -1.
 */
int virtio_gpu_init(void);

#endif /* ARCH_VIRTIO_GPU_H */
