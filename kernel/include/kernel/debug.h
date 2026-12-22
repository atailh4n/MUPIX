// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_DEBUG_H
#define KERNEL_DEBUG_H

#include <kernel/config.h>

/*
 * Category-gated kernel diagnostics.
 *
 * Use KDEBUG_<CATEGORY>() at the call site instead of an unconditional
 * console_puts()/console_put_hex() sequence.  A normal build compiles the
 * whole argument list away, so a debug-only helper never has to live in the
 * kernel binary.  The implementation (kdebug_printf) is linked only when
 * CONFIG_DEBUG is on.
 */

#if CONFIG_DEBUG
void kdebug_printf(const char *fmt, ...);
#define KDEBUG_PRINT(...) kdebug_printf(__VA_ARGS__)
#else
#define KDEBUG_PRINT(...) ((void)0)
#endif

#if CONFIG_DEBUG && CONFIG_DEBUG_MEMMAP
#define KDEBUG_MEMMAP(...) KDEBUG_PRINT(__VA_ARGS__)
#else
#define KDEBUG_MEMMAP(...) ((void)0)
#endif

#if CONFIG_DEBUG && CONFIG_DEBUG_KMALLOC
#define KDEBUG_KMALLOC(...) KDEBUG_PRINT(__VA_ARGS__)
#else
#define KDEBUG_KMALLOC(...) ((void)0)
#endif

#if CONFIG_DEBUG && CONFIG_DEBUG_PCI
#define KDEBUG_PCI(...) KDEBUG_PRINT(__VA_ARGS__)
#else
#define KDEBUG_PCI(...) ((void)0)
#endif

#if CONFIG_DEBUG && CONFIG_DEBUG_BOOT
#define KDEBUG_BOOT(...) KDEBUG_PRINT(__VA_ARGS__)
#else
#define KDEBUG_BOOT(...) ((void)0)
#endif

#if CONFIG_DEBUG && CONFIG_DEBUG_SCHED
#define KDEBUG_SCHED(...) KDEBUG_PRINT(__VA_ARGS__)
#else
#define KDEBUG_SCHED(...) ((void)0)
#endif

#endif /* KERNEL_DEBUG_H */
