// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <mupix_driver.h>

#include <errno.h>
#include <ipc.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/*
 * MUPIX Userspace Driver SDK runtime (MUPIX 0.7-E).
 *
 * Wraps the kernel's device/IRQ/DMA/MMIO syscalls (76..80, 98..106) and
 * /services/drvmgr IPC v2 handshake into a bounds-checked, portable C API.
 */

#define DRV_PAGE_SIZE 4096u

static uintptr_t g_mmio_cursor = (uintptr_t)MUPIX_DEVICE_AREA_BASE;

static int parse_u32_dec(const char *s, uint32_t *out)
{
    uint64_t v = 0;

    if (!s || *s < '0' || *s > '9' || !out)
        return -1;
    while (*s >= '0' && *s <= '9')
    {
        v = v * 10u + (uint32_t)(*s - '0');
        if (v > 0xFFFFFFFFULL)
            return -1;
        s++;
    }
    if (*s != '\0')
        return -1;
    *out = (uint32_t)v;
    return 0;
}

static size_t align_up_page(size_t n)
{
    return (n + (DRV_PAGE_SIZE - 1u)) & ~(size_t)(DRV_PAGE_SIZE - 1u);
}

static int mmio_bounds_ok(const mupix_drv_ctx_t *ctx, size_t offset,
                          size_t width)
{
    if (!ctx || !ctx->mmio_mapped || !ctx->mmio_virt)
        return 0;
    if (offset > (size_t)ctx->info.mmio_size)
        return 0;
    if (width > (size_t)ctx->info.mmio_size - offset)
        return 0;
    return 1;
}

static int pio_bounds_ok(const mupix_drv_ctx_t *ctx, uint32_t offset,
                         uint32_t width)
{
    if (!ctx || ctx->dev_fd < 0 || ctx->info.io_size == 0)
        return 0;
    if (offset > ctx->info.io_size)
        return 0;
    if (width > ctx->info.io_size - offset)
        return 0;
    return 1;
}

/* ------------------------------------------------------------------ */
/* Lifecycle & drvmgr handshake                                        */
/* ------------------------------------------------------------------ */

int mupix_drv_init_from_fd(mupix_drv_ctx_t *ctx, int claim_fd,
                           uint32_t expected_id, uint32_t expected_gen,
                           uint32_t expected_owner_gen)
{
    if (!ctx || claim_fd < 0)
    {
        errno = EINVAL;
        return -1;
    }

    memset(ctx, 0, sizeof(*ctx));
    ctx->dev_fd = claim_fd;
    ctx->drvmgr_ep = -1;
    ctx->stop_fd = -1;

    if (device_info(claim_fd, &ctx->info) < 0)
    {
        ctx->dev_fd = -1;
        return -1;
    }

    if ((expected_id != 0 && ctx->info.dev_id != expected_id) ||
        (expected_gen != 0 && ctx->info.dev_gen != expected_gen) ||
        (expected_owner_gen != 0 && ctx->info.owner_gen != expected_owner_gen))
    {
        ctx->dev_fd = -1;
        errno = ENODEV;
        return -1;
    }

    ctx->dev_id = ctx->info.dev_id;
    ctx->dev_gen = ctx->info.dev_gen;
    ctx->owner_gen = ctx->info.owner_gen;
    return 0;
}

int mupix_drv_init(mupix_drv_ctx_t *ctx, int argc, char **argv)
{
    uint32_t fd_u = 0, dev_id = 0, dev_gen = 0, owner_gen = 0;

    if (!ctx || argc < 5 || !argv)
    {
        errno = EINVAL;
        return -1;
    }

    if (parse_u32_dec(argv[1], &fd_u) < 0 ||
        parse_u32_dec(argv[2], &dev_id) < 0 ||
        parse_u32_dec(argv[3], &dev_gen) < 0 ||
        parse_u32_dec(argv[4], &owner_gen) < 0)
    {
        errno = EINVAL;
        return -1;
    }

    if (mupix_drv_init_from_fd(ctx, (int)fd_u, dev_id, dev_gen, owner_gen) < 0)
        return -1;

    if (argc >= 6 && argv[5])
    {
        uint32_t stop_u = 0;
        if (parse_u32_dec(argv[5], &stop_u) == 0)
            ctx->stop_fd = (int)stop_u;
    }
    return 0;
}

int mupix_drv_should_stop(mupix_drv_ctx_t *ctx)
{
    if (!ctx)
        return 1;
    if (ctx->stop_requested)
        return 1;
    if (ctx->stop_fd < 0)
        return 0;

    char sig = 0;
    errno = 0;
    const int n = (int)read(ctx->stop_fd, &sig, 1);
    if (n > 0 || n == 0)
    {
        ctx->stop_requested = 1;
        return 1;
    }
    if (errno == EAGAIN)
        return 0;

    ctx->stop_requested = 1;
    return 1;
}

static int send_bind_report(mupix_drv_ctx_t *ctx, int status)
{
    if (!ctx || ctx->dev_id == 0 || ctx->dev_gen == 0 || ctx->owner_gen == 0)
    {
        errno = EINVAL;
        return -1;
    }

    if (ctx->drvmgr_ep < 0)
        ctx->drvmgr_ep = service_open(DRV_SERVICE_NAME, ACCESS_IPC_CALL);
    if (ctx->drvmgr_ep < 0)
        return -1;

    mupix_ipc_msg_t m;
    ipc_msg_init(&m, DRV_IPC_PROTO);
    m.words[0] = (uint64_t)DRV_OP_BIND_REPORT |
                 ((uint64_t)ctx->dev_id << 32);
    m.words[1] = (uint64_t)ctx->dev_gen | ((uint64_t)ctx->owner_gen << 32);
    m.words[2] = (uint64_t)(int64_t)status;
    m.deadline_ns = 3000ULL * 1000000ULL;

    if (ipc_call_v2(ctx->drvmgr_ep, &m) < 0)
        return -1;

    const int rep = (int)(int64_t)m.words[0];
    if (rep < 0)
    {
        errno = -rep;
        return -1;
    }
    return 0;
}

int mupix_drv_report_ready(mupix_drv_ctx_t *ctx)
{
    return send_bind_report(ctx, 0);
}

int mupix_drv_report_failed(mupix_drv_ctx_t *ctx, int err)
{
    const int neg = err > 0 ? -err : (err < 0 ? err : -EIO);
    return send_bind_report(ctx, neg);
}

/* ------------------------------------------------------------------ */
/* MMIO mapping & bounds-checked register I/O                          */
/* ------------------------------------------------------------------ */

int mupix_drv_mmio_map(mupix_drv_ctx_t *ctx)
{
    if (!ctx || ctx->dev_fd < 0)
    {
        errno = EINVAL;
        return -1;
    }
    if (ctx->mmio_mapped)
        return 0;
    if (ctx->info.mmio_size == 0)
    {
        errno = ENODEV;
        return -1;
    }

    const size_t page_off = (size_t)(ctx->info.mmio_base & (DRV_PAGE_SIZE - 1u));
    const size_t map_len = align_up_page((size_t)ctx->info.mmio_size + page_off);
    const uintptr_t area_end = (uintptr_t)MUPIX_DEVICE_AREA_BASE +
                               (uintptr_t)MUPIX_DEVICE_AREA_SIZE;

    if (map_len == 0 || map_len > (size_t)MUPIX_DEVICE_AREA_SIZE)
    {
        errno = ENOMEM;
        return -1;
    }

    /* Try advancing cursor; wrap around once if needed. */
    for (int pass = 0; pass < 2; pass++)
    {
        if (g_mmio_cursor < (uintptr_t)MUPIX_DEVICE_AREA_BASE ||
            g_mmio_cursor + map_len > area_end ||
            g_mmio_cursor + map_len < g_mmio_cursor)
        {
            g_mmio_cursor = (uintptr_t)MUPIX_DEVICE_AREA_BASE;
        }

        void *cand = (void *)g_mmio_cursor;
        if (mmio_map(ctx->dev_fd, cand) == 0)
        {
            g_mmio_cursor += map_len;
            ctx->mmio_map_base = cand;
            ctx->mmio_map_len = map_len;
            ctx->mmio_virt = (volatile uint8_t *)cand + page_off;
            ctx->mmio_mapped = 1;
            return 0;
        }
        if (errno != EINVAL)
            return -1;
        g_mmio_cursor += map_len;
    }

    errno = ENOMEM;
    return -1;
}

int mupix_drv_mmio_unmap(mupix_drv_ctx_t *ctx)
{
    if (!ctx || !ctx->mmio_mapped)
        return 0;

    int rc = 0;
    if (ctx->dev_fd >= 0 && ctx->mmio_map_base)
        rc = device_mmio_unmap(ctx->dev_fd, ctx->mmio_map_base);

    ctx->mmio_mapped = 0;
    ctx->mmio_virt = 0;
    ctx->mmio_map_base = 0;
    ctx->mmio_map_len = 0;
    return rc;
}

int mupix_drv_mmio_read8(const mupix_drv_ctx_t *ctx, size_t offset,
                         uint8_t *out)
{
    if (!out || !mmio_bounds_ok(ctx, offset, 1u))
    {
        errno = EINVAL;
        return -1;
    }
    *out = *(volatile const uint8_t *)(ctx->mmio_virt + offset);
    __sync_synchronize();
    return 0;
}

int mupix_drv_mmio_read16(const mupix_drv_ctx_t *ctx, size_t offset,
                          uint16_t *out)
{
    if (!out || (offset & 1u) != 0 || !mmio_bounds_ok(ctx, offset, 2u))
    {
        errno = EINVAL;
        return -1;
    }
    *out = *(volatile const uint16_t *)(ctx->mmio_virt + offset);
    __sync_synchronize();
    return 0;
}

int mupix_drv_mmio_read32(const mupix_drv_ctx_t *ctx, size_t offset,
                          uint32_t *out)
{
    if (!out || (offset & 3u) != 0 || !mmio_bounds_ok(ctx, offset, 4u))
    {
        errno = EINVAL;
        return -1;
    }
    *out = *(volatile const uint32_t *)(ctx->mmio_virt + offset);
    __sync_synchronize();
    return 0;
}

int mupix_drv_mmio_write8(const mupix_drv_ctx_t *ctx, size_t offset,
                          uint8_t val)
{
    if (!mmio_bounds_ok(ctx, offset, 1u))
    {
        errno = EINVAL;
        return -1;
    }
    __sync_synchronize();
    *(volatile uint8_t *)(ctx->mmio_virt + offset) = val;
    __sync_synchronize();
    return 0;
}

int mupix_drv_mmio_write16(const mupix_drv_ctx_t *ctx, size_t offset,
                           uint16_t val)
{
    if ((offset & 1u) != 0 || !mmio_bounds_ok(ctx, offset, 2u))
    {
        errno = EINVAL;
        return -1;
    }
    __sync_synchronize();
    *(volatile uint16_t *)(ctx->mmio_virt + offset) = val;
    __sync_synchronize();
    return 0;
}

int mupix_drv_mmio_write32(const mupix_drv_ctx_t *ctx, size_t offset,
                           uint32_t val)
{
    if ((offset & 3u) != 0 || !mmio_bounds_ok(ctx, offset, 4u))
    {
        errno = EINVAL;
        return -1;
    }
    __sync_synchronize();
    *(volatile uint32_t *)(ctx->mmio_virt + offset) = val;
    __sync_synchronize();
    return 0;
}

/* ------------------------------------------------------------------ */
/* Bounds-checked Port I/O                                             */
/* ------------------------------------------------------------------ */

int mupix_drv_pio_in8(const mupix_drv_ctx_t *ctx, uint32_t offset, uint8_t *out)
{
    if (!out || !pio_bounds_ok(ctx, offset, 1u))
    {
        errno = EINVAL;
        return -1;
    }
    const int v = io_in(ctx->dev_fd, ctx->info.io_base + offset, 1u);
    if (v < 0)
        return -1;
    *out = (uint8_t)(v & 0xFF);
    return 0;
}

int mupix_drv_pio_in16(const mupix_drv_ctx_t *ctx, uint32_t offset,
                       uint16_t *out)
{
    if (!out || !pio_bounds_ok(ctx, offset, 2u))
    {
        errno = EINVAL;
        return -1;
    }
    const int v = io_in(ctx->dev_fd, ctx->info.io_base + offset, 2u);
    if (v < 0)
        return -1;
    *out = (uint16_t)(v & 0xFFFF);
    return 0;
}

int mupix_drv_pio_in32(const mupix_drv_ctx_t *ctx, uint32_t offset,
                       uint32_t *out)
{
    if (!out || !pio_bounds_ok(ctx, offset, 4u))
    {
        errno = EINVAL;
        return -1;
    }
    errno = 0;
    const int v = io_in(ctx->dev_fd, ctx->info.io_base + offset, 4u);
    if (v == -1 && errno != 0)
        return -1;
    *out = (uint32_t)v;
    return 0;
}

int mupix_drv_pio_out8(const mupix_drv_ctx_t *ctx, uint32_t offset, uint8_t val)
{
    if (!pio_bounds_ok(ctx, offset, 1u))
    {
        errno = EINVAL;
        return -1;
    }
    return io_out(ctx->dev_fd, ctx->info.io_base + offset, val, 1u);
}

int mupix_drv_pio_out16(const mupix_drv_ctx_t *ctx, uint32_t offset,
                        uint16_t val)
{
    if (!pio_bounds_ok(ctx, offset, 2u))
    {
        errno = EINVAL;
        return -1;
    }
    return io_out(ctx->dev_fd, ctx->info.io_base + offset, val, 2u);
}

int mupix_drv_pio_out32(const mupix_drv_ctx_t *ctx, uint32_t offset,
                        uint32_t val)
{
    if (!pio_bounds_ok(ctx, offset, 4u))
    {
        errno = EINVAL;
        return -1;
    }
    return io_out(ctx->dev_fd, ctx->info.io_base + offset, val, 4u);
}

/* ------------------------------------------------------------------ */
/* Scoped PCI configuration space reads (0.9-D, syscall 108)           */
/* ------------------------------------------------------------------ */

static int pci_read_ok(const mupix_drv_ctx_t *ctx, uint32_t offset,
                       uint32_t width)
{
    if (!ctx || ctx->dev_fd < 0 || ctx->info.bus_type != DEVICE_BUS_PCI)
        return 0;
    if (offset >= 256u || width > 256u - offset)
        return 0;
    if ((offset & (width - 1u)) != 0)
        return 0;
    return 1;
}

int mupix_drv_pci_read8(const mupix_drv_ctx_t *ctx, uint32_t offset,
                        uint8_t *out)
{
    uint32_t v = 0;

    if (!out || !pci_read_ok(ctx, offset, 1u))
    {
        errno = EINVAL;
        return -1;
    }
    if (device_pci_read(ctx->dev_fd, offset, 1u, &v) < 0)
        return -1;
    *out = (uint8_t)(v & 0xFFu);
    return 0;
}

int mupix_drv_pci_read16(const mupix_drv_ctx_t *ctx, uint32_t offset,
                         uint16_t *out)
{
    uint32_t v = 0;

    if (!out || !pci_read_ok(ctx, offset, 2u))
    {
        errno = EINVAL;
        return -1;
    }
    if (device_pci_read(ctx->dev_fd, offset, 2u, &v) < 0)
        return -1;
    *out = (uint16_t)(v & 0xFFFFu);
    return 0;
}

int mupix_drv_pci_read32(const mupix_drv_ctx_t *ctx, uint32_t offset,
                         uint32_t *out)
{
    uint32_t v = 0;

    if (!out || !pci_read_ok(ctx, offset, 4u))
    {
        errno = EINVAL;
        return -1;
    }
    if (device_pci_read(ctx->dev_fd, offset, 4u, &v) < 0)
        return -1;
    *out = v;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Scoped DMA allocation, free, and quiesce                            */
/* ------------------------------------------------------------------ */

int mupix_drv_dma_alloc(mupix_drv_ctx_t *ctx, size_t size,
                        mupix_drv_dma_buf_t *out)
{
    if (!ctx || ctx->dev_fd < 0 || !out || size == 0)
    {
        errno = EINVAL;
        return -1;
    }

    const size_t rounded = align_up_page(size);
    const int fd = device_dma_alloc(ctx->dev_fd, rounded, 0u);
    if (fd < 0)
        return -1;

    errno = 0;
    const uintptr_t pa = dma_phys(fd);
    if (pa == (uintptr_t)-1 && errno != 0)
    {
        close(fd);
        return -1;
    }

    void *va = mmap(0, rounded, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (va == MAP_FAILED)
    {
        close(fd);
        return -1;
    }
    if (munmap(va, rounded) < 0 || shm_map(fd, va, SHM_WRITABLE) < 0)
    {
        close(fd);
        return -1;
    }

    ctx->dma_quiesced = 0;
    out->fd = fd;
    out->virt = va;
    out->phys = (uint64_t)pa;
    out->size = rounded;
    return 0;
}

int mupix_drv_dma_free(mupix_drv_ctx_t *ctx, mupix_drv_dma_buf_t *buf)
{
    (void)ctx;
    if (!buf)
    {
        errno = EINVAL;
        return -1;
    }
    int rc = 0;
    if (buf->virt)
    {
        if (shm_unmap(buf->virt) < 0)
            rc = -1;
    }
    if (buf->fd >= 0)
        close(buf->fd);
    buf->fd = -1;
    buf->virt = 0;
    buf->phys = 0;
    buf->size = 0;
    return rc;
}

int mupix_drv_dma_quiesce(mupix_drv_ctx_t *ctx)
{
    if (!ctx || ctx->dev_fd < 0)
    {
        errno = EINVAL;
        return -1;
    }
    if (device_dma_quiesce(ctx->dev_fd) < 0)
        return -1;
    ctx->dma_quiesced = 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* IRQ wait & acknowledge                                              */
/* ------------------------------------------------------------------ */

int mupix_drv_irq_wait(mupix_drv_ctx_t *ctx, uint32_t timeout_ms,
                       uint32_t *count_out)
{
    if (!ctx || ctx->dev_fd < 0)
    {
        errno = EINVAL;
        return -1;
    }
    return device_irq_wait(ctx->dev_fd, timeout_ms, count_out);
}

int mupix_drv_irq_ack(mupix_drv_ctx_t *ctx)
{
    if (!ctx || ctx->dev_fd < 0)
    {
        errno = EINVAL;
        return -1;
    }
    return device_irq_ack(ctx->dev_fd);
}

/* ------------------------------------------------------------------ */
/* Liveness check & clean teardown                                     */
/* ------------------------------------------------------------------ */

int mupix_drv_is_alive(mupix_drv_ctx_t *ctx)
{
    mupix_device_info_t probe;

    if (!ctx || ctx->dev_fd < 0)
        return 0;

    if (device_info(ctx->dev_fd, &probe) < 0)
    {
        /*
         * Kernel revokes MMIO PTEs on device_revoke() / device_unregister().
         * Clear local MMIO state so teardown skips register accesses instead
         * of faulting on unmapped pages.
         */
        ctx->mmio_mapped = 0;
        ctx->mmio_virt = 0;
        ctx->mmio_map_base = 0;
        ctx->mmio_map_len = 0;
        return 0;
    }
    return 1;
}

void mupix_drv_release_unquiesced(mupix_drv_ctx_t *ctx)
{
    if (!ctx)
        return;

    (void)mupix_drv_mmio_unmap(ctx);
    ctx->dma_quiesced = 0;

    if (ctx->dev_fd >= 0)
    {
        (void)device_release(ctx->dev_fd);
        close(ctx->dev_fd);
        ctx->dev_fd = -1;
    }
}

void mupix_drv_shutdown(mupix_drv_ctx_t *ctx, int quiesce_dma)
{
    if (!ctx)
        return;

    (void)mupix_drv_mmio_unmap(ctx);

    if (quiesce_dma && ctx->dev_fd >= 0 && !ctx->dma_quiesced)
        (void)device_dma_quiesce(ctx->dev_fd);

    if (ctx->dev_fd >= 0)
    {
        (void)device_release(ctx->dev_fd);
        close(ctx->dev_fd);
        ctx->dev_fd = -1;
    }

    if (ctx->drvmgr_ep >= 0)
    {
        close(ctx->drvmgr_ep);
        ctx->drvmgr_ep = -1;
    }

    if (ctx->stop_fd >= 0)
    {
        close(ctx->stop_fd);
        ctx->stop_fd = -1;
    }
}
