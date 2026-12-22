// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_SYSCALL_INTERNAL_H
#define KERNEL_SYSCALL_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#include <kernel/errno.h>
#include <kernel/syscall.h>

/*
 * Private helpers and handler declarations shared within kernel/syscall/.
 *
 * External kernel code must include <kernel/syscall.h> instead.
 */

static inline int arg_to_fd(uintptr_t a, int *out)
{
    if (a > (uintptr_t)0x7FFFFFFFu)
        return -EBADF;
    *out = (int)a;
    return 0;
}

static inline int arg_to_i32(uintptr_t a, int *out)
{
#if UINTPTR_MAX > 0xFFFFFFFFu
    const intptr_t s = (intptr_t)a;
    if (s < -0x7FFFFFFFLL - 1 || s > 0x7FFFFFFFLL)
        return -EINVAL;
    *out = (int)s;
#else
    *out = (int)a;
#endif
    return 0;
}

static inline int arg_to_u32(uintptr_t a, uint32_t *out)
{
#if UINTPTR_MAX > 0xFFFFFFFFu
    if (a > 0xFFFFFFFFu)
        return -EINVAL;
#endif
    *out = (uint32_t)a;
    return 0;
}

/* process.c */
intptr_t sys_yield(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_fork(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                  uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_exit(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                  uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_execve(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_getpid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_wait(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                  uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_getuid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_getgid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_setuid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_setgid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_clone(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_gettid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_exit_group(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                        uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_getcpu(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_set_tid_address(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                             uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_kill(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                  uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_set_thread_area(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                             uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_get_thread_area(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                             uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_waitpid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_setpgid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_getpgid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_geteuid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_getegid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_getgroups(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                       uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_seteuid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_setegid(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_setgroups(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                       uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_getcred(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_cap_drop(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                      uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_cap_set_inheritable(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                 uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_token_create(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_token_apply(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5);

/* signal.c */
intptr_t sys_sigaction(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                       uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_sigprocmask(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_sigreturn(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                       uintptr_t a3, uintptr_t a4, uintptr_t a5);

/* time.c */
intptr_t sys_sleep(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_clock_gettime(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                           uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_clock_getres(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_gettimeofday(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_nanosleep(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                       uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_clock_nanosleep(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                             uintptr_t a3, uintptr_t a4, uintptr_t a5);

/* memory.c */
intptr_t sys_shm_create(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                        uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_shm_map(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_shm_unmap(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                       uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_brk(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                 uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_mmap(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                  uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_munmap(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_mprotect(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                      uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_futex(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_shm_size(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                      uintptr_t a3, uintptr_t a4, uintptr_t a5);

/* ipc.c */
intptr_t sys_endpoint_create(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                             uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_send(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                  uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_recv(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                  uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_call(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                  uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_reply(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_restrict(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                      uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_ipc_send_v2(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_ipc_recv_v2(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_ipc_call_v2(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_ipc_reply_v2(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_ipc_cancel(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                        uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_ipc_peer_cred(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                           uintptr_t a3, uintptr_t a4, uintptr_t a5);

/* filesystem.c */
intptr_t sys_open(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                  uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_readfd(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_writefd(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_closefd(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_readdir(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_stat(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                  uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_unlink(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_mkdir(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_lseek(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_fstat(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_dup(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                 uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_dup2(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                  uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_dup3(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                  uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_pipe2(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_getdents64(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                        uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_fcntl(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_chdir(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_getcwd(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_fchdir(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_openat(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_chmod(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_fchmod(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_chown(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_fchown(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_acl_get(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_acl_set(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                     uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_acl_delete(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                        uintptr_t a3, uintptr_t a4, uintptr_t a5);

/* mount.c */
intptr_t sys_mount(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_umount(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_root_switch(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5);

/* query.c */
intptr_t sys_query_class(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5);

/* filesystem.c: kernel VFS rename (139) */
intptr_t sys_rename(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5);

/* dev.c: /dev node registration (140, 141) */
intptr_t sys_dev_register(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_dev_unregister(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                            uintptr_t a3, uintptr_t a4, uintptr_t a5);

/* device.c */
intptr_t sys_mmio_map(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                      uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_io_in(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_io_out(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_dma_create(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                        uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_dma_phys(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                      uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_device_open(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_device_list(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_device_claim(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_device_release(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                            uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_device_set_security(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                 uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_device_poll_event(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                               uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_device_irq_wait(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                             uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_device_irq_ack(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                            uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_device_dma_alloc(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                              uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_device_dma_quiesce(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_device_mmio_unmap(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                               uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_device_info(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_device_pci_read(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                             uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_probe(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5);

/* 70..75 retired in 0.9-D (userspace netsrv). */

/* console.c */
intptr_t sys_print(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_clear(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_read(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                  uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_display_info(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                          uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_display_map(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                         uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_display_flush(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                           uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_display_read_input(uintptr_t a0, uintptr_t a1,
                                uintptr_t a2, uintptr_t a3,
                                uintptr_t a4, uintptr_t a5);
intptr_t sys_input_read(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                        uintptr_t a3, uintptr_t a4, uintptr_t a5);

/* system.c */
intptr_t sys_reboot(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                    uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_dmesg(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_shutdown(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                      uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_getrandom(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                       uintptr_t a3, uintptr_t a4, uintptr_t a5);
intptr_t sys_uname(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                   uintptr_t a3, uintptr_t a4, uintptr_t a5);

#endif /* KERNEL_SYSCALL_INTERNAL_H */
