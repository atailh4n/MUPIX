// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_BOOT_H
#define KERNEL_BOOT_H

#include <stdbool.h>
#include <stddef.h>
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

/* A fixed filesystem entry, independent of the userspace implementation. */
#define BOOT_INIT_FILE "init"
#define BOOT_INIT_PATH "/" BOOT_INIT_FILE

typedef struct boot_info {
    /*
     * Physical memory map.  May be NULL: pmm_init() has already run in
     * the architecture entry, so the generic code has no use for it.
     */
    const boot_memmap_t *memmap;

    /* MUPIXFS image base, or NULL when the boot loader supplied none. */
    const void *initrd;

    /* MUPIXFS image size in bytes (0 when initrd is NULL). */
    size_t initrd_size;

    /*
     * Raw bootloader command line (Multiboot cmdline, Multiboot2 tag 1 or
     * FDT /chosen/bootargs), or NULL.  It is not required to be
     * NUL-terminated; @cmdline_len is authoritative.  The memory stays
     * valid for the whole boot (the bootloader structures are reserved).
     */
    const char *cmdline;
    size_t cmdline_len;

    /* True when the architecture already started its periodic tick. */
    bool timer_running;
} boot_info_t;

/*
 * Generic kernel entry.  Never returns: it ends in the idle loop.
 */
void kernel_main(const boot_info_t *info);

/*
 * PID 1 argv built by kernel_main() from the boot command line: argv[0]
 * is BOOT_INIT_PATH, followed by the accepted boot tokens in order.  The
 * vector is NULL-terminated and owned by the kernel; envp is empty.
 */
char *const *boot_init_argv(int *argc);

/* Entry point of the reserved PID 1 task. Loads BOOT_INIT_PATH. */
void arch_enter_init(void);

#endif /* KERNEL_BOOT_H */
