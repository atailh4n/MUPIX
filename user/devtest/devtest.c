// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/devtest/devtest.c - device capability smoke test.
 *
 * Run the DMA mapping check on every boot. Exercise claim/release on the
 * test bus when present, or an idle disk. Never reconfigure a live disk.
 *
 * Prints one PASS/FAIL line per check; the exit status is the number of
 * failed checks (0 = everything passed).
 */
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
#include <fcntl.h>
#include <devfs.h>
#include <device.h>
#include <mupix_ids.h>
#include <ipc.h>
#include <sys/mman.h>

#define VIRTIO_MMIO_MAGIC 0x74726976u /* "virt", virtio spec 4.2.2 */

static mupix_device_info_t devices[DEVICE_MAX];
static int failures;

static void check(int ok, const char *what)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static void test_window(int dev, const mupix_device_info_t *info)
{
    void *const regs = (void *)MUPIX_DEVICE_AREA_BASE;

    errno = 0;
    if (mmio_map(dev, regs) == 0) {
        const volatile uint32_t *r = (const volatile uint32_t *)regs;

        /* Offset 0 of a virtio-mmio window is MagicValue. */
        check(r[0] == VIRTIO_MMIO_MAGIC,
              "virtio magic 0x74726976 read from the user mapping");
        check(device_mmio_unmap(dev, regs) == 0, "unmap the device window");

        check(mmio_map(dev, regs) == 0, "the window can be mapped again");
        check(mmio_map(dev, regs) < 0, "double map of the same window refused");
        device_mmio_unmap(dev, regs);
    } else if (errno == ENODEV) {
        /* ATA: port I/O instead of an MMIO window. */
        const uint32_t status = info->io_base + 7;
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

    check(shm_map(dma, (void *)(MUPIX_DEVICE_AREA_BASE + 4096), SHM_WRITABLE) < 0,
          "DMA buffer cannot occupy the MMIO aperture");

    /* Reserve a regular user VA. The device aperture is MMIO-only. */
    void *va = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (va == MAP_FAILED || munmap(va, 4096) < 0 ||
        shm_map(dma, va, SHM_WRITABLE) < 0) {
        check(0, "map the DMA buffer");
        close(dma);
        return;
    }
    check(1, "map the DMA buffer");
    memset(va, 0x5A, 4096);
    again = dma_phys(dma);
    check(again == phys, "dma_phys is stable across the mapping");

    check(shm_unmap(va) == 0, "unmap the DMA buffer");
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

static void test_non_root(const mupix_device_info_t *info)
{
    int pid;
    int status = -1;

    pid = fork();
    if (pid == 0) {
        if (setgid(1000) < 0 || setuid(1000) < 0)
            exit(2);

        /*
         * Identity alone is not privilege: drop every capability
         * explicitly (what a service policy without device rights does)
         * and every device operation must be refused by capability.
         */
        cap_drop(CAP_ALL_AUTH_A, CAP_ALL_AUTH_A, CAP_ALL_AUTH_A);

        errno = 0;
        if (device_claim(info->dev_id, info->dev_gen, DEVICE_ACCESS_READ, 0) >= 0 ||
            errno != EPERM)
            exit(5);
        errno = 0;
        if (device_open(info->name, DEVICE_ACCESS_READ | DEVICE_ACCESS_WRITE) >= 0)
            exit(1); /* a foreign identity must never get the capability */
        if (errno != EACCES)
            exit(3);

        /* DMA buffers are a capability as well. */
        errno = 0;
        if (dma_create(4096) >= 0 || errno != EPERM)
            exit(4);

        exit(0);
    }
    if (pid < 0) {
        check(0, "fork for the non-root test");
        return;
    }
    wait(&status);
    check(status == 0, "a capless identity is refused by capability");
}

static int saw_event(uint64_t *seq, uint32_t type, uint32_t id, uint32_t gen,
                     uint32_t owner)
{
    mupix_device_event_t ev;
    while (device_poll_event(seq, &ev) == 0)
        if (ev.type == type && ev.dev_id == id && ev.dev_gen == gen &&
            (!owner || ev.owner_gen == owner))
            return 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Device access model (task 02 VD1/VD2): discovery, inspection,       */
/* ownership.  Every check is a positive or a negative of one matrix   */
/* row; the inspection rows run on any device, the ownership rows need */
/* an idle one.                                                        */
/* ------------------------------------------------------------------ */

static void test_discovery_capless(void)
{
    int pid;
    int status = -1;

    pid = fork();
    if (pid == 0) {
        mupix_device_info_t one;

        (void)setgid(1000);
        (void)setuid(1000);
        cap_drop(CAP_ALL_AUTH_A, CAP_ALL_AUTH_A, CAP_ALL_AUTH_A);
        exit(device_list(&one, 1, 0) >= 0 ? 0 : 1);
    }
    if (pid < 0) {
        check(0, "fork for the discovery test");
        return;
    }
    wait(&status);
    check(status == 0,
          "VD1 discovery: device_list needs no capability or claim");
}

/* Row 1..3 and the read-only half of the matrix on @info's namespace node. */
static void test_inspection(const mupix_device_info_t *info)
{
    mupix_device_info_t got;
    uint32_t val = 0;
    int rfd;

    errno = 0;
    rfd = device_open(info->name, DEVICE_ACCESS_READ);
    check(rfd >= 0,
          "VD1 discovery: a namespace node opens read-only without a claim");
    if (rfd < 0)
        return;

    check(device_info(rfd, &got) == 0 && got.dev_id == info->dev_id &&
          got.dev_gen == info->dev_gen,
          "VD1 inspection: device_info works on a namespace handle");

    if (info->bus_type == DEVICE_BUS_PCI) {
        errno = 0;
        check(device_pci_read(rfd, 0, 4, &val) == 0 && val != 0xFFFFFFFFu,
              "VD1 inspection: device_pci_read reads config space");
    } else {
        errno = 0;
        check(device_pci_read(rfd, 0, 4, &val) < 0 && errno == ENODEV,
              "VD1 inspection: PCI config read refuses a non-PCI device");
    }
    errno = 0;
    check(device_pci_read(rfd, 0, 3, &val) < 0 && errno == EINVAL,
          "VD1 inspection: an invalid PCI config width is EINVAL");

    /* Inspection is read-only: WRITE on the node never becomes READ. */
    int wfd = device_open(info->name, DEVICE_ACCESS_WRITE);
    check(wfd >= 0, "VD1 discovery: the namespace node opens write-only");
    if (wfd >= 0) {
        errno = 0;
        check(device_info(wfd, &got) < 0 && errno == EACCES,
              "VD1 inspection: device_open(name, W) grants no info");
        errno = 0;
        check(device_pci_read(wfd, 0, 4, &val) < 0 && errno == EACCES,
              "VD1 inspection: device_open(name, W) grants no PCI read");
        close(wfd);
    }

    /* An inspection handle never controls hardware (rows 4..8, negative). */
    int rwfd = device_open(info->name,
                           DEVICE_ACCESS_READ | DEVICE_ACCESS_WRITE);
    check(rwfd >= 0, "VD1 discovery: the namespace node opens read-write");
    if (rwfd >= 0) {
        errno = 0;
        int rc = mmio_map(rwfd, (void *)MUPIX_DEVICE_AREA_BASE);
        check(rc < 0 && (errno == EACCES || errno == EBUSY),
              "VD1 ownership: namespace handle cannot map MMIO");
        errno = 0;
        check(io_in(rwfd, info->io_base, 1) < 0 &&
              (errno == EACCES || errno == EBUSY),
              "VD1 ownership: namespace handle cannot read I/O ports");
        errno = 0;
        uint32_t count = 0;
        check(device_irq_wait(rwfd, 0, &count) < 0 &&
              (errno == EACCES || errno == EBUSY),
              "VD1 ownership: namespace handle cannot subscribe to IRQ");
        errno = 0;
        check(device_dma_alloc(rwfd, 4096, 0) < 0 && errno == EACCES,
              "VD1 ownership: namespace handle cannot allocate DMA");
        close(rwfd);
    }
    close(rfd);
}

/* Rows 4..8 and the generation/revocation contract on an idle device. */
static void test_ownership(const mupix_device_info_t *info)
{
    mupix_device_info_t got;
    uint32_t o1 = 0, o2 = 0;
    int cfd;

    errno = 0;
    check(device_claim(info->dev_id, info->dev_gen + 77u, DEVICE_ACCESS_READ,
                       &o1) < 0 && errno == ENODEV,
          "VD2 generation: a stale dev_gen claim is ENODEV");

    cfd = device_claim(info->dev_id, info->dev_gen,
                       DEVICE_ACCESS_READ | DEVICE_ACCESS_WRITE, &o1);
    check(cfd >= 0 && o1 > 0,
          "VD2 ownership: claim succeeds and reports owner_gen");
    if (cfd < 0)
        return;

    check(device_info(cfd, &got) == 0 && got.owner_gen == o1 &&
          got.owner_kind == DEVICE_OWNER_USER &&
          got.owner_pid == (uint32_t)getpid(),
          "VD2 ownership: the claim reports itself as the user owner");

    errno = 0;
    check(device_claim(info->dev_id, info->dev_gen, DEVICE_ACCESS_READ,
                       &o2) < 0 && errno == EBUSY,
          "VD2 ownership: a second concurrent claim is EBUSY");

    /* A different process may still inspect the claimed device (row 3),
     * but never operates it. */
    int pid = fork();
    if (pid == 0) {
        mupix_device_info_t child_info;
        int nfd = device_open(info->name,
                              DEVICE_ACCESS_READ | DEVICE_ACCESS_WRITE);

        if (nfd < 0 || device_info(nfd, &child_info) < 0)
            exit(1);
        errno = 0;
        if (mmio_map(nfd, (void *)MUPIX_DEVICE_AREA_BASE) >= 0)
            exit(2);
        if (errno == EACCES) /* handle right missing */
            exit(3);
        uint32_t count = 0;
        errno = 0;
        if (device_dma_alloc(nfd, 4096, 0) >= 0 || errno != EACCES)
            exit(4);
        (void)count;
        exit(0);
    }
    if (pid > 0) {
        int status = -1;

        wait(&status);
        check(status == 0,
              "VD1 metadata: another process inspects but cannot control");
    } else {
        check(0, "fork for the metadata test");
    }

    check(device_release(cfd) == 0, "VD2 revocation: device_release succeeds");
    errno = 0;
    check(device_info(cfd, &got) < 0 && errno == ENODEV,
          "VD2 revocation: the released claim fd is ENODEV");
    errno = 0;
    check(mmio_map(cfd, (void *)MUPIX_DEVICE_AREA_BASE) < 0 && errno == ENODEV,
          "VD2 revocation: the released claim fd cannot map MMIO");
    close(cfd);

    /* A fresh claim starts a new ownership generation. */
    cfd = device_claim(info->dev_id, info->dev_gen,
                       DEVICE_ACCESS_READ | DEVICE_ACCESS_WRITE, &o2);
    check(cfd >= 0 && o2 != o1,
          "VD2 generation: a re-claim gets a new owner_gen");

    if (cfd >= 0 && info->mmio_size > 0) {
        check(mmio_map(cfd, (void *)MUPIX_DEVICE_AREA_BASE) == 0,
              "VD2 ownership: the owner maps the register window");
        check(device_release(cfd) == 0,
              "VD2 revocation: release tears down a live MMIO mapping");
        errno = 0;
        check(mmio_map(cfd, (void *)MUPIX_DEVICE_AREA_BASE) < 0 &&
              errno == ENODEV,
              "VD2 revocation: the mapping is gone with its claim");
    }
    if (cfd >= 0) {
        (void)device_release(cfd);
        close(cfd);
    }

    /* A claim is handle-refcounted: ownership ends with the last handle. */
    cfd = device_claim(info->dev_id, info->dev_gen,
                       DEVICE_ACCESS_READ | DEVICE_ACCESS_WRITE, &o2);
    check(cfd >= 0, "VD2 refcount: claim for the refcount test");
    if (cfd >= 0) {
        int dupfd = dup(cfd);

        check(dupfd >= 0, "VD2 refcount: duplicate the claim descriptor");
        if (dupfd >= 0) {
            close(cfd);
            errno = 0;
            check(device_claim(info->dev_id, info->dev_gen, DEVICE_ACCESS_READ,
                               &o1) < 0 && errno == EBUSY,
                  "VD2 refcount: a duplicate keeps ownership alive");
            close(dupfd);
            errno = 0;
            int again = device_claim(info->dev_id, info->dev_gen,
                                     DEVICE_ACCESS_READ, &o1);
            check(again >= 0,
                  "VD2 refcount: closing the last descriptor releases");
            if (again >= 0)
                close(again);
        }
    }
}

/*
 * Quarantine (VD2): a device whose DMA outlived its owner without a
 * quiesce must leave service and refuse inspection.  Only a disposable
 * test device may be sacrificed, never a live disk or NIC.
 */
static void test_quarantine(const mupix_device_info_t *info)
{
    static mupix_device_info_t list[DEVICE_MAX];
    uint32_t ogen = 0;
    int cfd, dfd;
    int n;

    if (info->bus_type != DEVICE_BUS_VIRTUAL ||
        strcmp(info->name, "test-dma") != 0 ||
        (info->flags & DEVICE_FLAG_NO_DMA)) {
        check(1, "VD2 quarantine: no disposable DMA device in this profile");
        return;
    }

    cfd = device_claim(info->dev_id, info->dev_gen,
                       DEVICE_ACCESS_READ | DEVICE_ACCESS_WRITE, &ogen);
    check(cfd >= 0, "VD2 quarantine: claim the disposable DMA device");
    if (cfd < 0)
        return;
    dfd = device_dma_alloc(cfd, 4096, 0);
    check(dfd >= 0, "VD2 quarantine: allocate a DMA buffer");
    if (dfd < 0) {
        (void)device_release(cfd);
        close(cfd);
        return;
    }

    /* Closing the last claim handle without quiescing leaves DMA live. */
    close(cfd);

    n = device_list(list, DEVICE_MAX, 0);
    int quarantined = 0;
    for (int i = 0; i < n; i++)
        if (list[i].dev_id == info->dev_id &&
            list[i].state == DEVICE_STATE_QUARANTINED)
            quarantined = 1;
    check(quarantined,
          "VD2 quarantine: unquiesced DMA marks the device QUARANTINED");

    int nfd = device_open(info->name, DEVICE_ACCESS_READ);
    mupix_device_info_t got;
    errno = 0;
    check(nfd >= 0 && device_info(nfd, &got) < 0 && errno == ENODEV,
          "VD2 quarantine: inspection of a quarantined device is ENODEV");
    if (nfd >= 0)
        close(nfd);
    errno = 0;
    errno = 0;
    check(device_claim(info->dev_id, info->dev_gen, DEVICE_ACCESS_READ,
                       &ogen) < 0 && errno == ENODEV,
          "VD2 quarantine: a quarantined device refuses a new claim");

    close(dfd);
}

static void test_dynamic_registry(const mupix_device_info_t *info, uint64_t seq)
{
    const uint32_t id = info->dev_id;
    const uint32_t gen = info->dev_gen;
    uint32_t ogen = 0;

    /* Wrong generation must fail with ENODEV. */
    errno = 0;
    check(device_claim(id, gen + 77u, DEVICE_ACCESS_READ | DEVICE_ACCESS_WRITE,
                       &ogen) < 0 && errno == ENODEV,
          "device_claim rejects stale/wrong generation with ENODEV");

    /* Claim device exclusively -> second claim must fail with EBUSY. */
    int cfd = device_claim(id, gen, DEVICE_ACCESS_READ | DEVICE_ACCESS_WRITE,
                           &ogen);
    /* An ATA sibling may share its ports with another active disk. */
    if (cfd < 0 && errno == EBUSY && info->bus_type == DEVICE_BUS_ISA)
        return;
    check(cfd >= 0 && ogen > 0, "device_claim succeeds with valid (id, gen)");
    if (cfd < 0)
        return;

    errno = 0;
    check(device_claim(id, gen, DEVICE_ACCESS_READ, 0) < 0 && errno == EBUSY,
          "second concurrent device_claim fails with EBUSY");

    /* Verify device_info() on claimed handle matches descriptor. */
    mupix_device_info_t dinfo;
    check(device_info(cfd, &dinfo) == 0 && dinfo.dev_id == id &&
          dinfo.dev_gen == gen && dinfo.owner_gen == ogen,
          "device_info() returns matching descriptor on claimed fd");

    if (info->kind == DEVICE_KIND_BLOCK)
        test_window(cfd, info);

    /* Verify device-scoped DMA allocation + quiesce + clean free (0.7-E). */
    int dfd = device_dma_alloc(cfd, 4096, 0);
    check(dfd >= 0, "device_dma_alloc succeeds on claimed fd");
    if (dfd >= 0)
    {
        uintptr_t dpa = dma_phys(dfd);
        check(dpa != 0 && (dpa & 0xFFFu) == 0,
              "device_dma_alloc buffer exposes page-aligned dma_phys");
        check(device_dma_quiesce(cfd) == 0, "device_dma_quiesce succeeds");
        close(dfd);
    }

    /* Verify CLAIMED event is delivered via device_poll_event(). */
    check(saw_event(&seq, DEVICE_EVENT_CLAIMED, id, gen, ogen),
          "device_poll_event delivers CLAIMED event");

    /* Release -> revokes handle immediately and emits RELEASED event. */
    check(device_release(cfd) == 0, "device_release succeeds");
    errno = 0;
    check(mmio_map(cfd, (void *)MUPIX_DEVICE_AREA_BASE) < 0 && errno == ENODEV,
          "revoked claim fd fails mmio_map with ENODEV");
    errno = 0;
    check(device_dma_alloc(cfd, 4096, 0) < 0 && errno == ENODEV,
          "revoked claim fd fails device_dma_alloc with ENODEV");
    check(saw_event(&seq, DEVICE_EVENT_RELEASED, id, gen, 0),
          "device_poll_event delivers RELEASED event");

    close(cfd);

    /*
     * 0.7-I close-without-unmap check: if an owner closes its claim fd while
     * holding a live MMIO VMA, the kernel must tear down the VMA immediately
     * so a subsequent claim can re-map at the exact same virtual address.
     */
    if (info->mmio_size > 0)
    {
        int cfd2 = device_claim(id, gen, DEVICE_ACCESS_READ | DEVICE_ACCESS_WRITE,
                                &ogen);
        check(cfd2 >= 0, "re-claim device for close-without-unmap MMIO check");
        if (cfd2 >= 0)
        {
            void *const regs = (void *)MUPIX_DEVICE_AREA_BASE;
            check(mmio_map(cfd2, regs) == 0, "map MMIO before closing claim fd");
            close(cfd2); /* Intentionally skip device_mmio_unmap & device_release! */

            int cfd3 = device_claim(id, gen,
                                    DEVICE_ACCESS_READ | DEVICE_ACCESS_WRITE,
                                    &ogen);
            check(cfd3 >= 0, "re-claim succeeds after close-without-unmap auto-release");
            if (cfd3 >= 0)
            {
                check(mmio_map(cfd3, regs) == 0,
                      "same MMIO VA immediately reusable after close-without-unmap");
                (void)device_release(cfd3);
                close(cfd3);
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* /dev (task 02 V7)                                                  */
/* ------------------------------------------------------------------ */

/* One fake device server: open succeeds, read returns a fixed string. */
static int srv_open(void *ctx, const devfs_req_t *req, uint32_t *token)
{
    (void)ctx;
    (void)req;
    *token = 1;
    return 0;
}

static int srv_read(void *ctx, uint32_t token, uint64_t off, void *buf,
                    uint32_t len, uint32_t *done)
{
    static const char msg[] = "hello devfs\n";
    uint32_t n = sizeof(msg) - 1;

    (void)ctx;
    (void)token;
    (void)off;
    if (n > len)
        n = len;
    memcpy(buf, msg, n);
    *done = n;
    return 0;
}

static int srv_write(void *ctx, uint32_t token, uint64_t off, const void *buf,
                     uint32_t len, uint32_t *done)
{
    (void)ctx;
    (void)token;
    (void)off;
    (void)buf;
    *done = len;
    return 0;
}

static int srv_close(void *ctx, uint32_t token)
{
    (void)ctx;
    (void)token;
    return 0;
}

/* Serve exactly @count requests on @ep as a registered /dev node. */
static void serve_count(int ep, int count)
{
    devfs_server_ops_t ops = {
        .open = srv_open,
        .read = srv_read,
        .write = srv_write,
        .close = srv_close,
    };

    for (int i = 0; i < count; i++) {
        uintptr_t words[4];
        int cap = -1;
        int st;

        if (recv(ep, words, &cap) < 0)
            break;
        st = devfs_server_handle(cap, &ops, NULL);
        if (cap >= 0)
            close(cap);
        reply((uintptr_t)st, 0, 0, 0);
    }
}

static void dev_identity(gid_t gid, int capless)
{
    gid_t groups[1] = { gid };

    (void)setgroups(1, groups);
    (void)setgid(gid);
    (void)setuid(1000);
    if (capless)
        cap_drop(CAP_ALL_AUTH_A, CAP_ALL_AUTH_A, CAP_ALL_AUTH_A);
}

static void test_dev_register_rules(void)
{
    int sync[2];
    int pid;
    int status = -1;

    if (pipe2(sync, 0) < 0) {
        check(0, "pipe for the /dev registration test");
        return;
    }

    pid = fork();
    if (pid == 0) {
        int ep;
        mupix_dev_sec_t sec = { 1000, 103, 0666 };
        mupix_dev_sec_t bad;
        char ready = 'R';

        close(sync[0]);
        dev_identity(103, 1);
        ep = endpoint_create();
        if (ep < 0)
            exit(1);

        /* V10 ownership rules: a capless caller cannot label a node with
         * an identity it does not have. */
        bad.uid = 0;
        bad.gid = 103;
        bad.mode = 0666;
        errno = 0;
        if (dev_register("baduid", ep, DEVFS_TYPE_CHR, &bad) >= 0 ||
            errno != EPERM)
            exit(1);
        bad.uid = 1000;
        bad.gid = 0;
        errno = 0;
        if (dev_register("badgid", ep, DEVFS_TYPE_CHR, &bad) >= 0 ||
            errno != EPERM)
            exit(1);
        bad.gid = 103;
        bad.mode = 04777;
        errno = 0;
        if (dev_register("badmode", ep, DEVFS_TYPE_CHR, &bad) >= 0 ||
            errno != EINVAL)
            exit(1);

        if (dev_register("devfwd0", ep, DEVFS_TYPE_CHR, &sec) < 0)
            exit(1);
        (void)write(sync[1], &ready, 1);
        close(sync[1]);
        serve_count(ep, 3);
        (void)dev_unregister("devfwd0");
        exit(0);
    }
    close(sync[1]);
    if (pid < 0) {
        close(sync[0]);
        check(0, "fork for the /dev registration test");
        return;
    }

    char ready = 0;
    int clean = 0;
    (void)read(sync[0], &ready, 1);
    close(sync[0]);
    check(ready == 'R', "a tty-group capless server registers a /dev node");

    if (ready == 'R') {
        int fd = open("/dev/devfwd0", O_RDONLY);
        char buf[32];

        check(fd >= 0, "open the registered /dev node");
        if (fd >= 0) {
            int n = read(fd, buf, sizeof(buf));

            if (n != 12 || memcmp(buf, "hello devfs\n", 12) != 0)
                printf("devtest: forwarded read returned %d (errno %d)\n",
                       n, errno);
            else
                clean = 1;
            check(n == 12 && memcmp(buf, "hello devfs\n", 12) == 0,
                  "read is forwarded to the registering server");
            close(fd);
        }
    }
    if (!clean)
        kill(pid, 9);
    wait(&status);
    check(clean && status == 0, "the /dev server child exits cleanly");
}

static void test_dev_register_denied(void)
{
    int pid;
    int status = -1;

    pid = fork();
    if (pid == 0) {
        mupix_dev_sec_t sec = { 1000, 1000, 0666 };
        gid_t groups[1] = { 1000 };
        int ep;

        (void)setgroups(1, groups);
        (void)setgid(1000);
        (void)setuid(1000);
        cap_drop(CAP_ALL_AUTH_A, CAP_ALL_AUTH_A, CAP_ALL_AUTH_A);
        ep = endpoint_create();
        if (ep < 0)
            exit(1);
        errno = 0;
        exit(dev_register("nogroup", ep, DEVFS_TYPE_CHR, &sec) < 0 &&
                     errno == EACCES
                 ? 0
                 : 1);
    }
    if (pid < 0) {
        check(0, "fork for the /dev group test");
        return;
    }
    wait(&status);
    check(status == 0,
          "a capless identity outside the /dev group cannot register (EACCES)");
}

static void test_dev_dead_server(void)
{
    int pid;
    int status = -1;

    pid = fork();
    if (pid == 0) {
        int ep;
        mupix_dev_sec_t sec = { 1000, 103, 0666 };

        dev_identity(103, 1);
        ep = endpoint_create();
        if (ep < 0 || dev_register("deadnode", ep, DEVFS_TYPE_CHR, &sec) < 0)
            exit(1);
        exit(0);
    }
    if (pid < 0) {
        check(0, "fork for the dead /dev server test");
        return;
    }
    wait(&status);

    errno = 0;
    check(open("/dev/deadnode", O_RDONLY) < 0 && errno == EIO,
          "a dead server makes open fail with EIO");

    /* The node survives its owner: CAP_FOWNER can retire the name. */
    check(dev_unregister("deadnode") == 0,
          "CAP_FOWNER unregisters a node owned by another identity");
}

static void test_devfs(void)
{
    char buf[64];
    struct mupix_stat st_dir = {0};
    struct mupix_stat st_null = {0}, st_zero = {0}, st_full = {0};
    struct mupix_stat st_random = {0}, st_urandom = {0};
    int fd;
    int ok;

    check(stat("/dev", &st_dir) == 0 && st_dir.type == MUPIX_S_IFDIR &&
          (st_dir.mode & 07777) == 01775 && st_dir.gid == MUPIX_GID_TTY,
          "/dev is a sticky directory in the terminal class group");

    fd = open("/dev/null", O_RDWR);
    check(fd >= 0, "/dev/null opens");
    if (fd >= 0) {
        check(write(fd, "abc", 3) == 3, "/dev/null discards writes");
        check(read(fd, buf, sizeof(buf)) == 0, "/dev/null reads end-of-file");
        close(fd);
    }

    fd = open("/dev/zero", O_RDONLY);
    check(fd >= 0, "/dev/zero opens");
    if (fd >= 0) {
        memset(buf, 0x5A, sizeof(buf));
        ok = read(fd, buf, sizeof(buf)) == (int)sizeof(buf);
        for (size_t i = 0; ok && i < sizeof(buf); i++)
            if (buf[i] != 0)
                ok = 0;
        check(ok, "/dev/zero reads zero bytes");
        close(fd);
    }

    fd = open("/dev/full", O_WRONLY);
    errno = 0;
    check(fd >= 0 && write(fd, "x", 1) < 0 && errno == ENOSPC,
          "/dev/full write fails with ENOSPC");
    if (fd >= 0)
        close(fd);

    fd = open("/dev/urandom", O_RDONLY);
    check(fd >= 0 && read(fd, buf, 8) == 8, "/dev/urandom reads entropy");
    if (fd >= 0)
        close(fd);

    check(stat("/dev/null", &st_null) == 0 && st_null.type == MUPIX_S_IFCHR &&
          st_null.rdev != 0 && st_null.uid == MUPIX_UID_BOOT &&
          st_null.gid == MUPIX_GID_BOOT &&
          (st_null.mode & 0777) == 0666,
          "stat /dev/null: chr node, 0666 root:root, rdev set");
    check(stat("/dev/zero", &st_zero) == 0, "stat /dev/zero");
    check(stat("/dev/full", &st_full) == 0, "stat /dev/full");
    check(stat("/dev/random", &st_random) == 0, "stat /dev/random");
    check(stat("/dev/urandom", &st_urandom) == 0, "stat /dev/urandom");
    check(st_null.ino != st_zero.ino && st_zero.ino != st_full.ino &&
          st_full.ino != st_random.ino && st_random.ino != st_urandom.ino,
          "every /dev node has a unique st_ino");
    check(st_null.rdev != st_zero.rdev && st_zero.rdev != st_full.rdev &&
          st_full.rdev != st_random.rdev && st_random.rdev != st_urandom.rdev,
          "every /dev node has a unique st_rdev");

    /* The directory lists its nodes. */
    fd = open("/dev", O_RDONLY);
    ok = 0;
    if (fd >= 0) {
        while (readdir(fd, buf, sizeof(buf)) == 0) {
            if (strcmp(buf, "null") == 0)
                ok = 1;
        }
        close(fd);
    }
    check(ok, "/dev readdir lists the built-in nodes");

    errno = 0;
    check(dev_unregister("null") < 0 && errno == EPERM,
          "a built-in node cannot be unregistered");

    /* Ownership rules for registration. */
    {
        int ep = endpoint_create();
        mupix_dev_sec_t sec = { (uint32_t)geteuid(), (uint32_t)getegid(), 0666 };
        struct mupix_stat st;

        check(ep >= 0, "endpoint for the dynamic /dev node");
        check(dev_register("devtest0", ep, DEVFS_TYPE_CHR, &sec) == 0,
              "register devtest0");
        check(stat("/dev/devtest0", &st) == 0 && st.type == MUPIX_S_IFCHR &&
              st.uid == (uint32_t)geteuid() && st.rdev != 0 &&
              st.rdev != st_null.rdev,
              "the dynamic node has its own rdev and owner");
        errno = 0;
        check(dev_register("devtest0", ep, DEVFS_TYPE_CHR, &sec) < 0 &&
              errno == EEXIST, "a duplicate name is EEXIST");
        sec.mode = 04777;
        errno = 0;
        check(dev_register("devtest1", ep, DEVFS_TYPE_CHR, &sec) < 0 &&
              errno == EINVAL, "set-id bits in sec.mode are EINVAL");
        sec.mode = 0666;
        errno = 0;
        check(dev_register("Bad Name", ep, DEVFS_TYPE_CHR, &sec) < 0 &&
              errno == EINVAL, "an invalid node name is EINVAL");
        check(dev_unregister("devtest0") == 0,
              "the owner unregisters its node");
        errno = 0;
        check(stat("/dev/devtest0", &st) < 0 && errno == ENOENT,
              "the unregistered name is gone");
        close(ep);
    }

    test_dev_register_rules();
    test_dev_register_denied();
    test_dev_dead_server();
}

int main(void)
{
    test_dma();
    test_devfs();
    errno = 0;
    check(device_open("no-such-device", DEVICE_ACCESS_READ) < 0 &&
          errno == ENOENT, "unknown device name is ENOENT");

    uint64_t seq = 0;
    int count = device_list(devices, DEVICE_MAX, &seq);
    check(count >= 0 && seq >= (uint64_t)count, "device_list returns a snapshot");
    const mupix_device_info_t *idle = NULL;
    for (int i = 0; i < count; ++i) {
        const mupix_device_info_t *d = &devices[i];
        if (d->bus_type == DEVICE_BUS_VIRTUAL && !strcmp(d->name, "test-dma"))
            idle = d;
        if (d->kind != DEVICE_KIND_BLOCK)
            continue;
        if (d->state == DEVICE_STATE_CLAIMED) {
            errno = 0;
            int fd = device_claim(d->dev_id, d->dev_gen, DEVICE_ACCESS_READ, NULL);
            check(fd < 0 && errno == EBUSY, "live disk refuses a second owner");
            if (fd >= 0)
                close(fd);
        } else if (!idle && d->state == DEVICE_STATE_UNBOUND &&
                   !(d->flags & DEVICE_FLAG_NO_DMA) &&
                   ((d->bus_type == DEVICE_BUS_VIRTIO_MMIO && d->device_id == 2) ||
                    (d->bus_type == DEVICE_BUS_ISA && d->class_code == 0x010100u))) {
            idle = d;
        }
    }
    if (idle) {
        test_ownership(idle);
        test_dynamic_registry(idle, seq);
    }
    if (count > 0) {
        test_inspection(&devices[0]);
        test_non_root(&devices[0]);
    }
    test_discovery_capless();
    if (idle)
        test_quarantine(idle);

    printf("devtest: %s (%d failure(s))\n", failures ? "FAIL" : "PASS",
           failures);
    return failures;
}
