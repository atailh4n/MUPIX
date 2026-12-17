/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_VIRTIO_NET_H
#define ARCH_VIRTIO_NET_H

#include <stdint.h>

int virtio_net_probe(void);
int virtio_net_init(uint32_t ip, uint32_t netmask, uint32_t gateway);

#endif /* ARCH_VIRTIO_NET_H */
