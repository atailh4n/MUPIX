/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef __ARCH_I386_ARCH_INIT_H
#define __ARCH_I386_ARCH_INIT_H

#include <arch/multiboot.h>
#include <stdint.h>

extern void mupixfs_init(void *mmap_addr);


/**
 * @brief Performs essential hardware and architecture-level initialization.
 * 
 * This function orchestrates the boot sequence, setting up the memory 
 * management unit, global descriptors, interrupt tables, and prepares
 * the environment for the high-level kernel execution.
 * 
 * @param magic The magic number provided by the bootloader for validation.
 * @param mb_info_phys Physical address of the Multiboot information
 *        structure, as handed over by the bootloader.
 */
void arch_init(unsigned int magic, uint32_t mb_info_phys);

/**
 * @brief Debug utility to print Multiboot information to the TTY.
 * 
 * Extracts and displays configuration details (bootloader name, memory map,
 * command line, modules) from the multiboot_info_t structure.
 * 
 * @param mbi Pointer to the Multiboot information structure.
 */
void arch_dump_multiboot_info(multiboot_info_t *mbi);

#endif // ARCH_ARCH_INIT_H