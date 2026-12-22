// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stddef.h>
#include <stdint.h>

#include <kernel/errno.h>
#include <kernel/errno_map.h>
#include <kernel/fd.h>
#include <kernel/ipc.h>

#include "internal.h"

/*
 * IPC syscalls (kernel/ipc/ipc.c):
 *
 *   28 endpoint_create()
 *   29 send(ep, m0, m1, m2, m3, cap)
 *   30 recv(ep, buf, cap_out)
 *   31 call(ep, m0, m1, m2, m3, out_buf)
 *   32 reply(m0, m1, m2, m3)
 *
 * On i386: eax = number, ebx/ecx/edx/esi/edi/ebp = a0..a5.  send/call use
 * all six (ebp carries the last argument); recv uses three; reply four.
 * On riscv64: a7 = number, a0..a5 = arguments.
 */
intptr_t sys_endpoint_create(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                             uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return errno_from_ipc(ipc_endpoint_create((uint32_t)a0));
}

intptr_t sys_send(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                  uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    int fd;
    if (arg_to_fd(a0, &fd) < 0)
        return errno_from_ipc(-1);
    return errno_from_ipc(ipc_send(fd, a1, a2, a3, a4, a5));
}

intptr_t sys_recv(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                  uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a3; (void)a4; (void)a5;
    int fd;
    if (arg_to_fd(a0, &fd) < 0)
        return errno_from_ipc(-1);
    return errno_from_ipc(ipc_recv(fd, (uintptr_t *)a1, (int *)a2));
}

intptr_t sys_call(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                  uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    int fd;
    if (arg_to_fd(a0, &fd) < 0)
        return errno_from_ipc(-1);
    return errno_from_ipc(ipc_call(fd, a1, a2, a3, a4, (uintptr_t *)a5));
}

intptr_t sys_reply(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a4; (void)a5;
    return errno_from_ipc(ipc_reply(a0, a1, a2, a3));
}

intptr_t sys_restrict(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                      uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    int fd;
    uint32_t mask;
    if (arg_to_fd(a0, &fd) < 0)
        return -EBADF;
    if (arg_to_u32(a1, &mask) < 0)
        return -EINVAL;
    return fd_restrict(fd, mask);
}

/*
 * IPC v2 (syscalls 91..95, kernel/ipc/ipc.c).
 */
intptr_t sys_ipc_send_v2(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    int fd;

    (void)a2; (void)a3; (void)a4; (void)a5;
    if (arg_to_fd(a0, &fd) < 0)
        return -EBADF;
    return ipc_send_v2(fd, (const mupix_ipc_msg_t *)a1);
}

intptr_t sys_ipc_recv_v2(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    int fd;

    (void)a2; (void)a3; (void)a4; (void)a5;
    if (arg_to_fd(a0, &fd) < 0)
        return -EBADF;
    return ipc_recv_v2(fd, (mupix_ipc_msg_t *)a1);
}

intptr_t sys_ipc_call_v2(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    int fd;

    (void)a2; (void)a3; (void)a4; (void)a5;
    if (arg_to_fd(a0, &fd) < 0)
        return -EBADF;
    return ipc_call_v2(fd, (mupix_ipc_msg_t *)a1);
}

intptr_t sys_ipc_reply_v2(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return ipc_reply_v2((const mupix_ipc_msg_t *)a0);
}

intptr_t sys_ipc_cancel(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                        uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    uint32_t tid;

    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    if (arg_to_u32(a0, &tid) < 0)
        return -EINVAL;
    return ipc_cancel(tid);
}

intptr_t sys_ipc_peer_cred(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                           uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    return ipc_peer_cred((const mupix_ipc_msg_t *)a0, (cred_info_t *)a1);
}
