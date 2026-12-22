// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef MUPIX_LIBNET_PLATFORM_H
#define MUPIX_LIBNET_PLATFORM_H

#include <stdint.h>

/* Provided at link time by the kernel, network server or test harness.
 * Deadlines use the separate 100 Hz tick source registered with libnet. */
uint64_t net_monotonic_ns(void);
uint32_t net_random_u32(void);

#endif
