/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_VIRTIO_INPUT_H
#define ARCH_VIRTIO_INPUT_H

#include <stdint.h>

/*
 * virtio-input (device id 18) on riscv64 over the virtio-mmio transport.
 *
 * QEMU creates one with `-device virtio-keyboard-device` on the virt
 * machine's virtio-mmio bus.  The device exposes two virtqueues:
 *
 *   queue 0  eventq   device -> driver: struct virtio_input_event
 *   queue 1  statusq  driver -> device: LED state and force feedback
 *
 * Only the event queue is used: the driver pre-posts event buffers and
 * drains them into a small byte ring that the console reads.  The status
 * queue (keyboard LEDs) is not needed for typing and is left untouched.
 *
 * Events are the Linux evdev payload: type/code/value.  The translation to
 * console bytes lives in kernel/input/keymap.c (host-tested).
 *
 * Bring-up order: virtio_input_init() runs after pmm_init() (it allocates
 * one frame for the event buffers) and before the first user task.
 */

/* Configuration space selectors (virtio spec 5.8.4). */
#define VIRTIO_INPUT_CFG_ID_NAME 0x01
#define VIRTIO_INPUT_CFG_ID_SERIAL 0x02
#define VIRTIO_INPUT_CFG_ID_DEVIDS 0x03
#define VIRTIO_INPUT_CFG_PROP_BITS 0x10
#define VIRTIO_INPUT_CFG_EV_BITS 0x11
#define VIRTIO_INPUT_CFG_ABS_INFO 0x12

/*
 * Device feature bit 5, from QEMU's virtio-input.h: the event queue
 * accepts buffers holding more than one event.  Accepted when offered;
 * the driver's buffers hold INPUT_EVENTS_PER_BUF events either way.
 */
#define VIRTIO_INPUT_F_EVENT_QF 5u

/* One event on the event queue (8 bytes, little endian). */
typedef struct virtio_input_event
{
    uint16_t type;
    uint16_t code;
    uint32_t value;
} virtio_input_event_t;

/*
 * virtio_input_init - Find and bring up the first virtio-input device
 *
 * Scans the device tree's virtio,mmio nodes for device id 18, negotiates
 * only the event-queue features, sets up queue 0 and pre-posts the event
 * buffers.  Prints one status line.
 *
 * Returns the number of devices brought up (0 or 1).
 */
int virtio_input_init(void);

/*
 * virtio_input_getc - Take one byte of keyboard input
 *
 * Drains completed event buffers (bounded) and pops one translated byte.
 * Non-blocking: returns -1 when no key is pending or no device was found.
 */
int virtio_input_getc(void);

#endif /* ARCH_VIRTIO_INPUT_H */
