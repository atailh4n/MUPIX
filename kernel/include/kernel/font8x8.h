/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_FONT8X8_H
#define KERNEL_FONT8X8_H

/*
 * The 8x8 font is shared with userland: the data and its canonical
 * declaration live in libc (libc/src/font8x8.c, libc/include/font8x8.h),
 * which the kernel include path makes reachable.  This header is kept so
 * kernel code can keep including <kernel/font8x8.h>.
 */
#include <font8x8.h>

#endif /* KERNEL_FONT8X8_H */
