// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stddef.h>
#include <stdint.h>

#include <arch/paging.h>

#include <kernel/console.h>
#include <kernel/display.h>
#include <kernel/errno.h>
#include <kernel/input.h>
#include <kernel/sched.h>
#include <kernel/task.h>

#include "internal.h"

/* Maximum string length to copy from userspace for sys_print. */
#define MAX_USER_STRING 1024

/**
 * sys_print - Write a string to the console
 * Args: a0 = string pointer (a1/a2 were the old color/newline hints and
 * are ignored, as before)
 */
intptr_t sys_print(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    char buf[MAX_USER_STRING];

    // Copy string from userspace with bounds checking
    const int len = strncpy_from_user(buf, (const char *)a0, MAX_USER_STRING);
    if (len < 0)
    {
        if (len == -ENAMETOOLONG)
        {
            console_puts(buf);
            return 0;
        }
        console_puts("sys_print: Invalid user string"); console_putc('\n');
        return len;
    }
    console_puts(buf);
    return 0;
}

/** sys_clear - Clear the screen (platform hook) */
intptr_t sys_clear(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    arch_syscall_clear_console();
    return 0;
}

/**
 * sys_read - Read one key
 * Args: a0 = destination buffer, a1 = size (must be >= 1)
 * Returns: 1 on success, or a negative errno (including -ENODEV when the
 * platform has no input source)
 */
intptr_t sys_read(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                  uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;

    char *buf = (char *)a0;
    int max;
    if (arg_to_i32(a1, &max) < 0 || max <= 0)
        return -EINVAL;
    if (!buf)
        return -EFAULT;

    /* Reject a bad destination before consuming a key. */
    if (!paging_user_range_ok(a0, 1, true))
        return -EFAULT;

    char c = 0;
    for (;;)
    {
        const sched_task_t *cur = sched_get_current();
        if (cur && cur->exit_requested)
            return -EINTR;
        const int got = arch_syscall_getchar();
        if (got < 0)
            return -ENODEV; // no input source on this platform
        if (got > 0)
        {
            c = (char)got;
            break;
        }
        task_yield();
    }

    /* No raw dereference: the range is validated again at store time. */
    if (copy_to_user(buf, &c, 1) < 0)
        return -EFAULT;
    return 1;
}

/*
 * Display object (task D3).  The capability is an ordinary fd; the display
 * layer validates it and every user pointer.
 *
 *   55 display_info(fd, out)          struct mupix_display_info { w,h,pitch,bpp }
 *   56 display_map(fd, vaddr, write)  map the fb frames as a shm VMA
 *   57 display_flush(fd, x, y, w, h)  clamp and push to the display
 *   58 display_read_input(fd, buf, n) blocking console input, one byte
 */
intptr_t sys_display_info(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    int fd;
    if (arg_to_fd(a0, &fd) < 0)
        return -EINVAL;
    return display_info(fd, (struct mupix_display_info *)a1);
}

intptr_t sys_display_map(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;
    int fd, writable;
    if (arg_to_fd(a0, &fd) < 0 || arg_to_i32(a2, &writable) < 0)
        return -EINVAL;
    return display_map(fd, a1, writable);
}

intptr_t sys_display_flush(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                           uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a5;
    int fd, x, y, w, h;
    if (arg_to_fd(a0, &fd) < 0 || arg_to_i32(a1, &x) < 0 ||
        arg_to_i32(a2, &y) < 0 || arg_to_i32(a3, &w) < 0 ||
        arg_to_i32(a4, &h) < 0)
        return -EINVAL;
    return display_flush(fd, x, y, w, h);
}

intptr_t sys_display_read_input(uintptr_t a0, uintptr_t a1,
                                uintptr_t a2, uintptr_t a3,
                                uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;
    int fd, len;
    if (arg_to_fd(a0, &fd) < 0 || arg_to_i32(a2, &len) < 0)
        return -EINVAL;
    return display_read_input(fd, (char *)a1, len);
}

intptr_t sys_input_read(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                        uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    uint32_t max = 0;
    uint32_t timeout_ms = 0;
    mupix_input_event_t tmp[16];
    int n;

    (void)a3; (void)a4; (void)a5;
    if (a0 == 0)
        return -EFAULT;
    if (arg_to_u32(a1, &max) < 0 || max == 0)
        return -EINVAL;
    if (arg_to_u32(a2, &timeout_ms) < 0)
        return -EINVAL;

    if (max > 16u)
        max = 16u;

    n = input_read_events(tmp, max, timeout_ms);
    if (n < 0)
        return n;
    if (copy_to_user((void *)a0, tmp, (size_t)n * sizeof(mupix_input_event_t)) < 0)
        return -EFAULT;
    return n;
}
