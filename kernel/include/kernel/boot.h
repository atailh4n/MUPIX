/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_BOOT_H
#define KERNEL_BOOT_H

#include <stdbool.h>
#include <stddef.h>
#include <kernel/block.h>
#include <kernel/pmm.h>

/*
 * Boot contract between the architecture entry and the generic kernel.
 *
 * The architecture entry owns every hardware-specific step: console
 * bring-up, CPU tables, per-CPU state, the physical memory manager, the
 * heap, paging, interrupt controllers, SMP, block drivers and the timer.
 * Once that is done it fills a boot_info_t and calls kernel_main(), which
 * runs the policy shared by every architecture.
 *
 * The console MUST already be initialized when kernel_main() runs: the
 * generic code prints through it and the architecture entry is the only
 * place that knows how to bring the backend up.
 */
typedef struct boot_info {
    /*
     * Physical memory map.  May be NULL: pmm_init() has already run in
     * the architecture entry, so the generic code has no use for it.
     */
    const boot_memmap_t *memmap;

    /* First registered block device, or NULL when there is no disk. */
    block_device_t *disk;

    /* MUPIXFS image base, or NULL when the boot loader supplied none. */
    const void *initrd;

    /* MUPIXFS image size in bytes (0 when initrd is NULL). */
    size_t initrd_size;

    /* True when the architecture already started its periodic tick. */
    bool timer_running;
} boot_info_t;

/*
 * Generic kernel entry.  Never returns: it ends in the idle loop.
 */
void kernel_main(const boot_info_t *info);

/*
 * Architecture hook that starts the first user process (init).  i386
 * creates init_wrapper, riscv64 execs /init; the exec mechanism itself is
 * intentionally not unified here.
 */
void arch_start_init(void);

#endif /* KERNEL_BOOT_H */
