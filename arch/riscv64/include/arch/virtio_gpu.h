#ifndef ARCH_VIRTIO_GPU_H
#define ARCH_VIRTIO_GPU_H

#include <stdbool.h>
#include <stdint.h>

/*
 * virtio-gpu driver on the modern virtio-pci transport (riscv64).
 *
 * The GPU's control queue (queue 0) carries 2D commands: create a 2D
 * resource, attach the kernel framebuffer as its backing, point scanout 0
 * at it, and flush damaged rectangles after drawing.  The framebuffer is a
 * contiguous physical run exposed to the generic framebuffer core
 * (kernel/fb.h) as a 1024x768 B8G8R8X8 descriptor, so the framebuffer text
 * console (kernel/fb_console.h) can draw on it.
 *
 * Bring-up is split in two because of the direct-map constraint on
 * riscv64: the PCI BARs must be mapped before pmm_init(), while the
 * framebuffer and the virtqueue rings need the PMM.
 */

/* Geometry of the scanout this driver creates (32 bpp, pitch = width*4). */
#define VIRTIO_GPU_WIDTH  1024u
#define VIRTIO_GPU_HEIGHT 768u

/*
 * virtio_gpu_probe - Find the virtio-gpu PCI function and map its BARs
 *
 * Call after pci_init() and before pmm_init().  Prints one "[--]" line when
 * no usable device exists and returns -1; returns 0 otherwise.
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

#endif /* ARCH_VIRTIO_GPU_H */
