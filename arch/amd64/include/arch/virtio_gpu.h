/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_VIRTIO_GPU_H
#define ARCH_VIRTIO_GPU_H

#include <stdbool.h>
#include <stdint.h>

int virtio_gpu_probe(void);
int virtio_gpu_init(void);

#endif /* ARCH_VIRTIO_GPU_H */
