// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/console.h>
#include <kernel/fb_console.h>

#include <kernel/errno.h>
#include <kernel/object.h>
#include <kernel/sched.h>
#include <kernel/syscall.h>
#include <kernel/task.h>

#include <arch/user.h>

/*
 * The console object: the handle-able face of the console.
 *
 * One object type with no body.  read() returns one byte of console input
 * (blocking exactly like syscall 11: yield while no key is pending) and
 * write() prints every byte through console_putc().  fds 0/1/2 are handles
 * to an instance of this type, installed at user-mode entry.
 */

static object_type_t console_object_type_desc = {
    .name = "console",
    .parse = NULL,   /* a console cannot contain a path */
    .destroy = NULL, /* no body, nothing to release */
};

void console_object_init(void)
{
    /*
     * The type descriptor is static; there is nothing to register with the
     * object manager (types are not globally listed).  The hook exists so
     * console_init() owns the lifecycle if that ever changes.
     */
}

struct object_type *console_object_type(void)
{
    return &console_object_type_desc;
}

int console_input_read(void *buf, size_t len, size_t *done)
{
    if (!buf || !done)
        return -EINVAL;

    *done = 0;
    if (len == 0)
        return 0;

    for (;;)
    {
        const int got = arch_syscall_getchar();

        if (got < 0)
            return -ENODEV; /* no input source on this platform */
        if (got > 0)
        {
            /*
             * @buf is user memory.  A block above loses the arch's
             * user-access window (SUM on riscv64 is CPU state), so the
             * single store is bracketed again here -- same reasoning as
             * the pipe copy.
             */
            const uintptr_t old = arch_user_access_begin();
            *(char *)buf = (char)got;
            arch_user_access_end(old);
            *done = 1;
            return 0;
        }
        /*
         * About to wait for the next key: push any pending partial line
         * (the prompt, the last echoed character) to the framebuffer.
         * Complete lines flush on their own; a no-op without a display.
         */
        fb_console_flush();
        task_yield();
    }
}

int console_object_read(struct object_header *object, void *buf, size_t len,
                        size_t *done)
{
    (void)object;

    return console_input_read(buf, len, done);
}

int console_object_write(struct object_header *object, const void *buf,
                         size_t len, size_t *done)
{
    (void)object;

    if (!buf || !done)
        return -EINVAL;

    /*
     * The syscall layer has validated the user range and bracketed the
     * whole call (SUM on riscv64), so the bytes can be read directly.
     * One console lock for the whole buffer: a write(2) is atomic at the
     * console, so another process (or an interrupt) cannot land in the
     * middle of it.
     */
    console_write((const char *)buf, len);

    *done = len;
    return 0;
}
