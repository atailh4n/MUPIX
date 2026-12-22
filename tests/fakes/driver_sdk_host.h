// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef TESTS_FAKES_DRIVER_SDK_HOST_H
#define TESTS_FAKES_DRIVER_SDK_HOST_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* Host-side declarations for compiling real libc/src/driver_sdk.c against
 * the real kernel/device/device.c and kernel/mm/shmem.c in test_driver_sdk.c. */

#define ACCESS_IPC_CALL (1u << 4)
#define SHM_WRITABLE    1u

struct mupix_device_info;
struct mupix_ipc_msg;

int sdk_device_info(int dev_fd, struct mupix_device_info *out);
int sdk_mmio_map(int dev_fd, void *vaddr);
int sdk_device_mmio_unmap(int dev_fd, void *vaddr);
int sdk_io_in(int dev_fd, uint32_t port, uint32_t width);
int sdk_io_out(int dev_fd, uint32_t port, uint32_t value, uint32_t width);
int sdk_device_dma_alloc(int dev_fd, size_t size, uint32_t flags);
int sdk_device_dma_quiesce(int dev_fd);
uintptr_t sdk_dma_phys(int fd);
int sdk_shm_map(int fd, void *vaddr, uint32_t flags);
int sdk_shm_unmap(void *vaddr);
int sdk_device_irq_wait(int dev_fd, uint32_t timeout_ms, uint32_t *count_out);
int sdk_device_irq_ack(int dev_fd);
int sdk_device_release(int dev_fd);
__attribute__((weak)) int sdk_device_pci_read(int dev_fd, uint32_t offset,
                                              uint32_t width, uint32_t *val_out)
{
    (void)dev_fd; (void)offset; (void)width; (void)val_out;
    return -1;
}
int sdk_service_open(const char *name, unsigned int access);
int sdk_ipc_call_v2(int ep_fd, struct mupix_ipc_msg *msg);
int sdk_close(int fd);
ssize_t sdk_read(int fd, void *buf, size_t count);
void *sdk_mmap(void *addr, size_t len, int prot, int flags, int fd, long off);
int sdk_munmap(void *addr, size_t len);

#define device_info        sdk_device_info
#define mmio_map           sdk_mmio_map
#define device_mmio_unmap  sdk_device_mmio_unmap
#define io_in              sdk_io_in
#define io_out             sdk_io_out
#define device_dma_alloc   sdk_device_dma_alloc
#define device_dma_quiesce sdk_device_dma_quiesce
#define dma_phys           sdk_dma_phys
#define shm_map            sdk_shm_map
#define shm_unmap          sdk_shm_unmap
#define device_irq_wait    sdk_device_irq_wait
#define device_irq_ack     sdk_device_irq_ack
#define device_release     sdk_device_release
#define device_pci_read    sdk_device_pci_read
#define service_open       sdk_service_open
#define ipc_call_v2        sdk_ipc_call_v2
#define close              sdk_close
#define read               sdk_read
#define mmap               sdk_mmap
#define munmap             sdk_munmap

#endif /* TESTS_FAKES_DRIVER_SDK_HOST_H */
