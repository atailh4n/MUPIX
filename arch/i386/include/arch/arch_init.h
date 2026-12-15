#ifndef __ARCH_I386_ARCH_INIT_H
#define __ARCH_I386_ARCH_INIT_H

#include <arch/multiboot.h>

extern void mupixfs_init(void *mmap_addr);


/**
 * @brief Performs essential hardware and architecture-level initialization.
 * 
 * This function orchestrates the boot sequence, setting up the memory 
 * management unit, global descriptors, interrupt tables, and prepares
 * the environment for the high-level kernel execution.
 * 
 * @param magic The magic number provided by the bootloader for validation.
 * @param mb_info Pointer to the Multiboot information structure.
 */
void arch_init(unsigned int magic, multiboot_info_t *mb_info);

/**
 * @brief Debug utility to print Multiboot information to the TTY.
 * 
 * Extracts and displays configuration details (bootloader name, memory map,
 * command line, modules) from the multiboot_info_t structure.
 * 
 * @param mbi Pointer to the Multiboot information structure.
 */
void arch_dump_multiboot_info(multiboot_info_t *mbi);

/**
 * @brief Puts the CPU into a low-power state until an interrupt occurs.
 * 
 * This is the standard procedure for the idle task/loop of the architecture.
 */
void arch_idle(void);

#endif // ARCH_ARCH_INIT_H