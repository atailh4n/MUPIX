// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/blksrv/blksrv.c - the user-space block server.
 *
 * The first hardware driver outside ring 0: it owns a block device
 * capability (/devices/hda... on ATA, /devices/vda... on virtio-blk),
 * performs the I/O itself (ata.c / virtio_blk.c), and serves requests from
 * clients over one IPC endpoint.
 *
 * USAGE: blksrv <endpoint-fd>
 *
 * The shell starts it like consrv: create an endpoint, fork, pass the
 * server end to this program.  The server publishes that endpoint as
 * /services/block and clients discover it by name.  The protocol is
 * libc/include/block_ipc.h (sdk/ABI.md section 6.7).
 *
 * DEVICE CHOICE: the server prefers a second disk (hdc/hdb on i386,
 * vdb on riscv64) so the kernel's /disk mount keeps its own device and
 * driver.  Taking over the only virtio-blk device would reset the queue the
 * in-kernel driver is using; switching /disk to this server is the
 * filesystem-server task, not this one.  Without any block device the
 * server still serves the endpoint and answers every request with
 * -ENODEV, so a client gets an error instead of blocking forever.
 */
#include "dev.h"

#include <block_ipc.h>
#include <device.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define BLKSRV_MAX_WINDOW (1024u * 1024u) /* SHM_MAX_SIZE */

static int parse_fd(const char *s)
{
    int v = 0;

    if (!s || !*s)
        return -1;
    for (; *s; s++) {
        if (*s < '0' || *s > '9')
            return -1;
        v = v * 10 + (*s - '0');
    }
    return v;
}

#if defined(__i386__) || defined(__x86_64__)
/* Prefer the secondary channel: the kernel's /disk usually sits on hda. */
static const char *const device_names[] = { "hdc", "hdb", "hda", "hdd" };
static const char *const backend_name = "ATA PIO";
#else
/* Prefer a data disk: taking vda over would reset the kernel's queue. */
static const char *const device_names[] = { "vdb", "vda" };
static const char *const backend_name = "virtio-blk";
#endif

static int blk_open(blk_dev_t *dev)
{
    for (unsigned i = 0; i < sizeof(device_names) / sizeof(device_names[0]);
         i++) {
#if defined(__i386__) || defined(__x86_64__)
        if (ata_open(dev, device_names[i]) == BLKSRV_OK)
            return BLKSRV_OK;
#else
        if (virtio_blk_open(dev, device_names[i]) == BLKSRV_OK)
            return BLKSRV_OK;
#endif
    }
    return BLKSRV_ERR_NODEV;
}

/*
 * Map the client's buffer capability, run the transfer, unmap.  The handle
 * itself is closed by the caller.
 */
static int handle_io(blk_dev_t *dev, uintptr_t op, uint64_t lba,
                     uint32_t count, int cap, uintptr_t *bytes_out)
{
    uint8_t *buf;
    uintptr_t pa = 0;
    uint64_t len;
    int rc;

    if (count == 0) {
        *bytes_out = 0;
        return 0;
    }
    if (cap < 0)
        return -EINVAL;
    if (lba > dev->sector_count || count > dev->sector_count - lba)
        return -ERANGE;

    len = (uint64_t)count * dev->sector_size;
    if (len > BLOCK_IPC_MAX_BYTES)
        return -ERANGE;

    /*
     * Validate the backing shm/DMA object size BEFORE mapping or issuing
     * hardware DMA: otherwise a client sending a 4 KiB DMA buffer with a
     * 64 KiB read/write request would DMA over adjacent physical RAM.
     */
    const int cap_size = shm_size(cap);
    if (cap_size < 0)
        return -EINVAL;
    if ((uint64_t)cap_size < len)
        return -ERANGE;

    buf = blk_map_object(cap, BLKSRV_MAX_WINDOW);
    if (!buf)
        return -EINVAL;

    /* A DMA buffer exposes its physical address; the virtio backend needs
     * it, the ATA backend copies through the CPU and ignores it. */
    const uintptr_t phys = dma_phys(cap);

    if (phys != (uintptr_t)-1)
        pa = phys;

    if (op == BLOCK_OP_READ)
        rc = dev->read(dev, lba, count, buf, pa);
    else if (dev->write)
        rc = dev->write(dev, lba, count, buf, pa);
    else
        rc = -EROFS;

    shm_unmap(buf);

    if (rc < 0)
        return rc;

    *bytes_out = (uintptr_t)len;
    return 0;
}

int main(int argc, char **argv)
{
    blk_dev_t dev;
    int have_dev;
    int ep;
    int ready_fd = -1;

    if (argc < 2) {
        write(2, "blksrv: usage: blksrv <endpoint-fd> [ready-fd]\n", 46);
        return 1;
    }
    ep = parse_fd(argv[1]);
    ready_fd = argc > 2 ? parse_fd(argv[2]) : -1;
    if (ep < 0 || (argc > 2 && ready_fd < 0)) {
        write(2, "blksrv: bad endpoint fd\n", 25);
        return 1;
    }

    memset(&dev, 0, sizeof(dev));
    have_dev = blk_open(&dev) == BLKSRV_OK;

    if (have_dev) {
        printf("blksrv: opened /devices/%s (%s), %d sectors of %d bytes\n",
               dev.name, backend_name, (int)(uint32_t)dev.sector_count,
               (int)dev.sector_size);
    } else {
        printf("blksrv: no block device found; serving errors only\n");
    }

    /*
     * Name the endpoint for clients: /services/block.  A failure (non-root,
     * name already taken) is reported but the server keeps serving the
     * descriptor it was started with.
     */
    if (object_publish(ep, "block") < 0)
        printf("blksrv: cannot publish /services/block (errno %d)\n", errno);

    /*
     * The endpoint is live now: every request gets an answer (data or an
     * error).  Tell the shell before entering the serve loop, so fssrv is
     * started only after this server can reply.
     */
    if (ready_fd >= 0) {
        const char ready = 'R';

        write(ready_fd, &ready, 1);
        close(ready_fd);
    }

    for (;;) {
        uintptr_t msg[4];
        uintptr_t rep[4] = { 0, 0, 0, 0 };
        int cap = -1;

        /* The endpoint is the only way a client reaches us; losing it means
         * the shell (and every client) is gone, so stop instead of spinning. */
        if (recv(ep, msg, &cap) < 0)
            return 1;

        const uint64_t lba = block_ipc_lba(msg[BLOCK_REQ_LBA_HI],
                                          msg[BLOCK_REQ_LBA_LO]);

        if (msg[BLOCK_REQ_OP] == BLOCK_OP_QUERY) {
            if (have_dev) {
                rep[BLOCK_REP_STATUS] = 0;
                rep[BLOCK_REP_BYTES] = dev.sector_size;
                rep[BLOCK_REP_VALUE0] = (uintptr_t)(uint32_t)dev.sector_count;
                rep[BLOCK_REP_VALUE1] = (uintptr_t)(uint32_t)(dev.sector_count >> 32);
            } else {
                rep[BLOCK_REP_STATUS] = (uintptr_t)-ENODEV;
            }
        } else if (msg[BLOCK_REQ_OP] == BLOCK_OP_READ ||
                   msg[BLOCK_REQ_OP] == BLOCK_OP_WRITE) {
            if (!have_dev) {
                rep[BLOCK_REP_STATUS] = (uintptr_t)-ENODEV;
            } else {
                uintptr_t bytes = 0;
                const int rc = handle_io(&dev, msg[BLOCK_REQ_OP], lba,
                                        (uint32_t)msg[BLOCK_REQ_COUNT], cap,
                                        &bytes);

                if (rc < 0) {
                    rep[BLOCK_REP_STATUS] = (uintptr_t)rc;
                } else {
                    rep[BLOCK_REP_STATUS] = 0;
                    rep[BLOCK_REP_BYTES] = bytes;
                }
            }
        } else {
            rep[BLOCK_REP_STATUS] = (uintptr_t)-EINVAL;
        }

        if (cap >= 0)
            close(cap);

        if (send(ep, rep[0], rep[1], rep[2], rep[3], -1) < 0)
            return 1;
    }
}
