// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdint.h>
#include <device.h>

/*
 * Device capability wrappers (syscalls 76..81).
 *
 * The raw entry points return the kernel result unchanged and syscall()
 * applies the usual errno translation: a failure returns -1 with errno set.
 * dma_phys is the one exception worth remembering: a physical address is a
 * success value, so it comes back as an unsigned word -- only a value in
 * the kernel's negative-errno range would look like a failure, and a
 * page-aligned buffer cannot be there except at 0xFFFFF000 (sdk/ABI.md).
 */
extern uintptr_t syscall(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c);
extern uintptr_t syscall5(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c,
                         uintptr_t d, uintptr_t e);
extern uintptr_t syscall6(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c,
                         uintptr_t d, uintptr_t e, uintptr_t f);

int device_open(const char *name, unsigned int access)
{
    return (int)syscall(81, (uintptr_t)name, (uintptr_t)access, 0);
}

int mmio_map(int dev_fd, void *vaddr)
{
    return (int)syscall(76, (uintptr_t)dev_fd, (uintptr_t)vaddr, 0);
}

int io_in(int dev_fd, uint32_t port, uint32_t width)
{
    return (int)syscall(77, (uintptr_t)dev_fd, (uintptr_t)port,
                        (uintptr_t)width);
}

int io_out(int dev_fd, uint32_t port, uint32_t value, uint32_t width)
{
    return (int)syscall5(78, (uintptr_t)dev_fd, (uintptr_t)port,
                         (uintptr_t)value, (uintptr_t)width, 0);
}

int dma_create(unsigned int size)
{
    return (int)syscall(79, (uintptr_t)size, 0, 0);
}

uintptr_t dma_phys(int fd)
{
    return syscall(80, (uintptr_t)fd, 0, 0);
}

int shm_size(int fd)
{
    return (int)syscall(90, (uintptr_t)fd, 0, 0);
}

int device_list(mupix_device_info_t *buf, unsigned int max, uint64_t *seq_out)
{
    return (int)syscall(97, (uintptr_t)buf, (uintptr_t)max, (uintptr_t)seq_out);
}

int device_claim(uint32_t dev_id, uint32_t expected_gen, unsigned int access,
                 uint32_t *owner_gen_out)
{
    return (int)syscall5(98, (uintptr_t)dev_id, (uintptr_t)expected_gen,
                         (uintptr_t)access, (uintptr_t)owner_gen_out, 0);
}

int device_release(int dev_fd)
{
    return (int)syscall(99, (uintptr_t)dev_fd, 0, 0);
}

int device_poll_event(uint64_t *after_seq_inout, mupix_device_event_t *ev_out)
{
    return (int)syscall(100, (uintptr_t)after_seq_inout, (uintptr_t)ev_out, 0);
}

int device_irq_wait(int dev_fd, uint32_t timeout_ms, uint32_t *count_out)
{
    return (int)syscall(101, (uintptr_t)dev_fd, (uintptr_t)timeout_ms,
                        (uintptr_t)count_out);
}

int device_irq_ack(int dev_fd)
{
    return (int)syscall(102, (uintptr_t)dev_fd, 0, 0);
}

int device_dma_alloc(int dev_fd, size_t size, uint32_t flags)
{
    return (int)syscall(103, (uintptr_t)dev_fd, (uintptr_t)size,
                        (uintptr_t)flags);
}

int device_dma_quiesce(int dev_fd)
{
    return (int)syscall(104, (uintptr_t)dev_fd, 0, 0);
}

int device_mmio_unmap(int dev_fd, void *vaddr)
{
    return (int)syscall(105, (uintptr_t)dev_fd, (uintptr_t)vaddr, 0);
}

int device_info(int dev_fd, mupix_device_info_t *out)
{
    return (int)syscall(106, (uintptr_t)dev_fd, (uintptr_t)out, 0);
}

int device_pci_read(int dev_fd, uint32_t offset, uint32_t width,
                    uint32_t *val_out)
{
    return (int)syscall5(108, (uintptr_t)dev_fd, (uintptr_t)offset,
                         (uintptr_t)width, (uintptr_t)val_out, 0);
}

/* Init device policy (CAP_DEVICE_CLAIM): owner/group/mode of /devices nodes. */
int device_set_security(const char *match, unsigned int uid,
                        unsigned int gid, unsigned int mode)
{
    return (int)syscall6(134, (uintptr_t)match, (uintptr_t)uid,
                         (uintptr_t)gid, (uintptr_t)mode, 0, 0);
}
