/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_USER_VM_H
#define KERNEL_USER_VM_H

#include <stddef.h>
#include <stdint.h>
#include <kernel/types.h>

/**
 * Per-process user address-space regions and the brk/mmap syscalls
 * (kernel/mm/user_vm.c).
 *
 * One task owns:
 *   - a brk heap growing UP from the end of the loaded image,
 *   - an mmap area growing DOWN from just below the user stack,
 * both tracked together with the image and stack in the task's VMA list
 * (kernel/include/kernel/vma.h).
 */

struct sched_task;
struct process;

/* PROT_* bits (the user ABI values). */
#define USER_PROT_NONE  0u
#define USER_PROT_READ  (1u << 0)
#define USER_PROT_WRITE (1u << 1)
#define USER_PROT_EXEC  (1u << 2)

/* mmap flags (Linux values, the subset this ABI supports). */
#define USER_MAP_SHARED    0x01
#define USER_MAP_PRIVATE   0x02
#define USER_MAP_FIXED     0x10
#define USER_MAP_ANONYMOUS 0x20

/* Hard cap on the brk heap; the stack guard can make it smaller. */
#define USER_HEAP_MAX (64u * 1024u * 1024u)

/**
 * user_vm_setup - Initialize the regions of a freshly exec'd image
 * @proc:        current process (its VMA list must have been released)
 * @image_end:   highest loaded ELF segment end
 * @stack_base:  first page of the user stack
 * @stack_pages: number of stack pages
 *
 * Resets the VMA list, sets brk_start = page_align_up(image_end),
 * brk_current = brk_start, brk_limit = min(brk_start + USER_HEAP_MAX,
 * stack guard), mmap_hint = stack_base, and records the stack itself as a
 * VMA_KIND_STACK node.  The heap VMA appears when brk first grows.
 */
void user_vm_setup(struct process *proc, uintptr_t image_end,
                   uintptr_t stack_base, uintptr_t stack_pages);

/** user_brk - brk(2): query (addr == 0) or move the program break. */
intptr_t user_brk(uintptr_t addr);

/** user_mmap - anonymous private mmap(2); returns the address or -errno. */
intptr_t user_mmap(void *addr, size_t len, int prot, int flags, int fd,
                   uint32_t offset);

/** user_munmap - munmap(2); returns 0 or -errno. */
intptr_t user_munmap(void *addr, size_t len);

/** user_mprotect - mprotect(2); returns 0 or -errno. */
intptr_t user_mprotect(void *addr, size_t len, int prot);

#endif /* KERNEL_USER_VM_H */
