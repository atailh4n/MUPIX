// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/arch_init.h>
#include <arch/acpi.h>
#include <arch/console.h>
#include <arch/gdt.h>
#include <arch/idt.h>
#include <arch/io.h>
#include <arch/paging.h>
#include <arch/tls.h>
#include <arch/vga.h>
#include <kernel/console.h>
#include <kernel/errno.h>
#include <kernel/fb_console.h>
#include <kernel/sched.h>
#include <kernel/syscall.h>
#include <kernel/task.h>

#define MSR_IA32_EFER  0xC0000080u
#define MSR_IA32_STAR  0xC0000081u
#define MSR_IA32_LSTAR 0xC0000082u
#define MSR_IA32_FMASK 0xC0000084u

#define EFER_SCE       (1ULL << 0)
/* Clear IF (0x200), DF (0x400), TF (0x100), AC (0x40000) on SYSCALL entry. */
#define SYSCALL_FMASK  0x0000000000040700ULL

extern void syscall_entry_64(void);

void arch_syscall_init(void)
{
    uint64_t efer = rdmsr64(MSR_IA32_EFER);
    efer |= EFER_SCE;
    wrmsr64(MSR_IA32_EFER, efer);

    /*
     * IA32_STAR:
     *   [47:32] = kernel CS (0x08); kernel SS = 0x08 + 8 = 0x10
     *   [63:48] = sysret base (0x10); user SS = 0x10 + 8 | 3 = 0x1B,
     *             user CS64 = 0x10 + 16 | 3 = 0x23
     */
    const uint64_t star = ((uint64_t)0x10ULL << 48) | ((uint64_t)0x08ULL << 32);
    wrmsr64(MSR_IA32_STAR, star);
    wrmsr64(MSR_IA32_LSTAR, (uint64_t)(uintptr_t)syscall_entry_64);
    wrmsr64(MSR_IA32_FMASK, SYSCALL_FMASK);
}

void amd64_syscall_entry(struct regs *r)
{
    sched_task_t *cur = sched_get_current();
    const uint32_t num = (uint32_t)r->rax;

    uintptr_t args[6] = {
        (uintptr_t)r->rdi,
        (uintptr_t)r->rsi,
        (uintptr_t)r->rdx,
        (uintptr_t)r->r10,
        (uintptr_t)r->r8,
        (uintptr_t)r->r9,
    };

    /*
     * Publish the live Ring-3 register frame ONLY for fork/clone so the
     * reaper never sees a stack pointer in cur->user_regs after exit/exec.
     */
    struct regs *saved_regs = cur ? cur->user_regs : NULL;
    const int published =
        (cur && (num == SYS_FORK || num == SYS_CLONE ||
                 num == SYS_SIGRETURN));
    if (published)
        cur->user_regs = r;

    __asm__ volatile("sti");
    const intptr_t ret = syscall_dispatch(num, args);
    __asm__ volatile("cli");

    if (published)
        cur->user_regs = saved_regs;

    r->rax = (uint64_t)ret;

    if (cur && cur->exit_requested)
        task_exit(cur->proc ? cur->proc->exit_status : 0);
}

/* ---- generic syscall platform hooks ---- */

void arch_syscall_clear_console(void)
{
    if (fb_console_active())
        fb_console_clear();
    else
        vga_clear_screen();
}

int arch_power(uint32_t mode)
{
    if (mode == POWER_MODE_RESET)
    {
        acpi_reboot();
        /* acpi_reboot() triple-faults as its last resort: unreachable. */
        return -ENODEV;
    }
    if (mode == POWER_MODE_OFF)
    {
        acpi_shutdown();
        /*
         * acpi_shutdown() parks once \_S5 was written; returning means the
         * firmware had no usable S5 path.
         */
        return -ENODEV;
    }
    return -EINVAL;
}

int arch_syscall_getchar(void)
{
    return (int)(unsigned char)console_getc();
}

/*
 * amd64 TLS: set/get IA32_FS_BASE for the current thread (canonical lower
 * half user addresses only).
 */
int arch_syscall_set_thread_area(uintptr_t u_info)
{
    sched_task_t *cur = sched_get_current();
    if (!cur)
        return -EINVAL;
    if (u_info >= USER_TOP)
        return -EINVAL;

    cur->fs_base = (uint64_t)u_info;
    arch_write_fs_base(cur->fs_base);
    return 0;
}

int arch_syscall_get_thread_area(uintptr_t u_info)
{
    sched_task_t *cur = sched_get_current();
    if (!cur || !u_info)
        return -EINVAL;

    uint64_t base = cur->fs_base;
    if (copy_to_user((void *)u_info, &base, sizeof(base)) < 0)
        return -EFAULT;
    return 0;
}
