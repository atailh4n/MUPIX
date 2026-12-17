// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/devtest/devtest.c - device capability smoke test.
 *
 * Exercises the ring-3 device interface (syscalls 76..81):
 *
 *   - open the first block device capability (/devices/vda on virtio-blk,
 *     /devices/hda on ATA) by name;
 *   - map its MMIO window at the fixed user/device area and read the
 *     virtio magic value directly from the registers (riscv64), or read
 *     the ATA status port and verify a port outside the device's range is
 *     refused (i386);
 *   - allocate a DMA buffer, learn its physical address, map and fill it,
 *     and check the address is stable and page aligned;
 *   - check a plain shm never reveals a physical address;
 *   - fork a child that drops to uid 1000 and cannot open the device.
 *
 * Prints one PASS/FAIL line per check; the exit status is the number of
 * failed checks (0 = everything passed).
 */
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
#include <device.h>
#include <sys/mman.h>

#define VIRTIO_MMIO_MAGIC 0x74726976u /* "virt", virtio spec 4.2.2 */

/* Where the DMA buffer is mapped for the fill test. */
#define DMA_TEST_VADDR ((void *)(MUPIX_DEVICE_AREA_BASE + 0x1000))

static int failures;

static void check(int ok, const char *what)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

/* First block device: virtio-blk (vda) or ATA (hda). */
static int open_block_device(const char **name_out)
{
    static const char *const names[] = { "vda", "hda", "vdb", "hdb" };

    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        int fd = device_open(names[i],
                             DEVICE_ACCESS_READ | DEVICE_ACCESS_WRITE);

        if (fd >= 0) {
            *name_out = names[i];
            return fd;
        }
    }
    return -1;
}

/* ATA command-block base for hda/hdb (primary) or hdc/hdd (secondary). */
static uint32_t ata_status_port(const char *name)
{
    const char drive = name[2]; /* 'a'..'d' */

    return (drive == 'a' || drive == 'b') ? 0x1F7u : 0x177u;
}

static void test_window(int dev, const char *name)
{
    void *const regs = (void *)MUPIX_DEVICE_AREA_BASE;

    errno = 0;
    if (mmio_map(dev, regs) == 0) {
        const volatile uint32_t *r = (const volatile uint32_t *)regs;

        /* Offset 0 of a virtio-mmio window is MagicValue. */
        check(r[0] == VIRTIO_MMIO_MAGIC,
              "virtio magic 0x74726976 read from the user mapping");
        check(munmap(regs, 4096) == 0, "munmap of the device window");

        check(mmio_map(dev, regs) == 0, "the window can be mapped again");
        check(mmio_map(dev, regs) < 0, "double map of the same window refused");
        munmap(regs, 4096);
    } else if (errno == ENODEV) {
        /* ATA: port I/O instead of an MMIO window. */
        const uint32_t status = ata_status_port(name);
        const int value = io_in(dev, status, 1);

        check(value >= 0 && value != 0xFF, "ATA status port readable");
        check(io_in(dev, 0x2F8, 1) < 0, "port outside the device range denied");
        check(io_out(dev, 0x2F8, 0, 1) < 0, "port write outside the range denied");
        check(io_in(dev, status, 3) < 0, "invalid port width denied");
    } else {
        check(0, "mmio_map failed for an unexpected reason");
    }

    /* Outside the reserved user/device area. */
    check(mmio_map(dev, (void *)0x1000) < 0,
          "mmio_map outside the device area refused");

    /* The handle's grant is the authority: a zero-rights copy is useless. */
    {
        int none = cap_restrict(dev, 0);

        check(none >= 0, "restrict the device handle to no rights");
        if (none >= 0) {
            check(mmio_map(none, regs) < 0,
                  "mmio_map needs READ|WRITE on the handle");
            close(none);
        }
    }
}

static void test_dma(void)
{
    int dma;
    int plain;
    uintptr_t phys;
    uintptr_t again;

    dma = dma_create(4096);
    check(dma >= 0, "dma_create(4096)");
    if (dma < 0)
        return;

    phys = dma_phys(dma);
    check(phys != 0 && (phys & 0xFFF) == 0,
          "dma_phys returns a page-aligned physical address");

    check(shm_map(dma, DMA_TEST_VADDR, SHM_WRITABLE) == 0,
          "map the DMA buffer");
    memset(DMA_TEST_VADDR, 0x5A, 4096);
    again = dma_phys(dma);
    check(again == phys, "dma_phys is stable across the mapping");

    check(shm_unmap(DMA_TEST_VADDR) == 0, "unmap the DMA buffer");
    close(dma);

    plain = shm_create(4096);
    check(plain >= 0, "shm_create(4096)");
    if (plain >= 0) {
        errno = 0;
        check(dma_phys(plain) == (uintptr_t)-1 && errno == EINVAL,
              "plain shm does not reveal a physical address");
        close(plain);
    }
}

static void test_non_root(int dev, const char *name)
{
    int pid;
    int status = -1;

    pid = fork();
    if (pid == 0) {
        /* The capability is inherited by fork; drop it before dropping
         * the uid, then try to obtain it again as uid 1000. */
        close(dev);
        if (setgid(1000) < 0 || setuid(1000) < 0)
            exit(2);

        errno = 0;
        if (device_open(name, DEVICE_ACCESS_READ | DEVICE_ACCESS_WRITE) >= 0)
            exit(1); /* non-root must never get the capability */
        if (errno != EACCES)
            exit(3);

        /* DMA buffers are a root capability as well. */
        errno = 0;
        if (dma_create(4096) >= 0 || errno != EACCES)
            exit(4);

        exit(0);
    }
    if (pid < 0) {
        check(0, "fork for the non-root test");
        return;
    }
    wait(&status);
    check(status == 0, "non-root open of the device fails with EACCES");
}

int main(void)
{
    const char *name = 0;
    int dev = open_block_device(&name);

    if (dev < 0) {
        printf("devtest: SKIP (no block device capability)\n");
        return 0;
    }
    printf("devtest: /devices/%s on fd %d\n", name, dev);

    errno = 0;
    check(device_open("no-such-device", DEVICE_ACCESS_READ) < 0 &&
          errno == ENOENT, "unknown device name is ENOENT");

    test_window(dev, name);
    test_dma();

    /* Last: the child closes the inherited device descriptor. */
    test_non_root(dev, name);

    close(dev);
    printf("devtest: %s (%d failure(s))\n", failures ? "FAIL" : "PASS",
           failures);
    return failures;
}
