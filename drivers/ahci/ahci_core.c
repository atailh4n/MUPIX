// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * drivers/ahci/ahci_core.c - Portable AHCI 1.3.1 / SATA driver core built
 * strictly on public MUPIX Driver SDK headers (MUPIX 0.8-D).
 */
#include "ahci_core.h"

#include <errno.h>
#include <string.h>

#ifndef AHCI_POLL_ITERS
#define AHCI_POLL_ITERS 5000000u
#endif
#ifndef AHCI_CMD_FAST_SPINS
#define AHCI_CMD_FAST_SPINS 64u
#endif
#ifndef AHCI_IRQ_SLICE_MS
#define AHCI_IRQ_SLICE_MS 2u
#endif
#ifndef AHCI_MAX_IRQ_WAITS
#define AHCI_MAX_IRQ_WAITS 2500u
#endif
#ifndef AHCI_IRQ_MAX_MISSES
#define AHCI_IRQ_MAX_MISSES 8u
#endif

static inline void ahci_mb_release(void)
{
    __atomic_thread_fence(__ATOMIC_RELEASE);
}

static inline void ahci_mb_acquire(void)
{
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
}

static inline void ahci_relax(void)
{
#if defined(__i386__) || defined(__x86_64__)
    __asm__ volatile("pause" ::: "memory");
#else
    __asm__ volatile("" ::: "memory");
#endif
}

static int r32(const ahci_dev_t *dev, uint32_t off, uint32_t *out)
{
    return mupix_drv_mmio_read32(dev->sdk, off, out);
}

static int w32(const ahci_dev_t *dev, uint32_t off, uint32_t val)
{
    return mupix_drv_mmio_write32(dev->sdk, off, val);
}

/*
 * True when a failed IRQ wait means interrupts will never work again for this
 * device (revoked capability or unsupported transport).  The kernel returns a
 * raw negative errno while libc/host wrappers return -1 and set errno.
 */
static int ahci_irq_unavailable(int wrc)
{
    if (wrc == -ENODEV || wrc == -ENOSYS || wrc == -EOPNOTSUPP)
        return 1;
    if (wrc == -1 && (errno == ENODEV || errno == ENOSYS ||
                      errno == EOPNOTSUPP))
        return 1;
    return 0;
}

/* Inspect/clear pending port and global interrupt status, then unmask. */
static void ahci_irq_ack(ahci_dev_t *dev)
{
    uint32_t is = 0, pis = 0;

    (void)r32(dev, AHCI_REG_IS, &is);
    if (dev->port_base != 0 &&
        r32(dev, dev->port_base + AHCI_PX_IS, &pis) == 0 && pis != 0)
        (void)w32(dev, dev->port_base + AHCI_PX_IS, pis);
    if (dev->use_irq && dev->sdk->info.irq != 0)
        (void)mupix_drv_irq_ack(dev->sdk);
}

/*
 * Wait one bounded IRQ slice.  Returns 1 when an interrupt was consumed, 0 on
 * timeout or once IRQ assistance has been permanently disabled for polling.
 */
static int ahci_irq_wait(ahci_dev_t *dev)
{
    if (!dev->use_irq || dev->sdk->info.irq == 0)
        return 0;

    uint32_t count = 0;
    const int wrc = mupix_drv_irq_wait(dev->sdk, AHCI_IRQ_SLICE_MS, &count);

    if (wrc == 0)
    {
        dev->irq_misses = 0;
        dev->irq_events++;
        ahci_irq_ack(dev);
        return 1;
    }
    if (ahci_irq_unavailable(wrc))
    {
        dev->use_irq = 0;
        return 0;
    }
    if (++dev->irq_misses >= AHCI_IRQ_MAX_MISSES)
        dev->use_irq = 0;
    return 0;
}

static void copy_ata_string(char *dst, size_t cap, const uint16_t *words,
                            size_t word_count)
{
    size_t pos = 0;
    for (size_t i = 0; i < word_count && pos + 2 < cap; i++)
    {
        const uint16_t w = words[i];
        const char hi = (char)((w >> 8) & 0xFFu);
        const char lo = (char)(w & 0xFFu);
        dst[pos++] = (hi >= 0x20 && hi <= 0x7E) ? hi : ' ';
        dst[pos++] = (lo >= 0x20 && lo <= 0x7E) ? lo : ' ';
    }
    while (pos > 0 && dst[pos - 1] == ' ')
        pos--;
    dst[pos] = '\0';
}

static int ahci_port_stop(const ahci_dev_t *dev, uint32_t pbase)
{
    uint32_t cmd = 0;

    /* Mask port interrupts before quiescing the command engine. */
    (void)w32(dev, pbase + AHCI_PX_IE, 0u);

    if (r32(dev, pbase + AHCI_PX_CMD, &cmd) < 0)
        return -EIO;

    if (cmd & (AHCI_PXCMD_ST | AHCI_PXCMD_FRE))
    {
        cmd &= ~(AHCI_PXCMD_ST | AHCI_PXCMD_FRE);
        if (w32(dev, pbase + AHCI_PX_CMD, cmd) < 0)
            return -EIO;
    }

    for (uint32_t i = 0; i < AHCI_POLL_ITERS; i++)
    {
        if (r32(dev, pbase + AHCI_PX_CMD, &cmd) < 0)
            return -EIO;
        if (!(cmd & (AHCI_PXCMD_CR | AHCI_PXCMD_FR)))
            return 0;
        ahci_relax();
    }
    return -ETIMEDOUT;
}

static int ahci_port_start(const ahci_dev_t *dev, uint32_t pbase)
{
    uint32_t cmd = 0;
    for (uint32_t i = 0; i < AHCI_POLL_ITERS; i++)
    {
        if (r32(dev, pbase + AHCI_PX_CMD, &cmd) < 0)
            return -EIO;
        if (!(cmd & AHCI_PXCMD_CR))
            break;
        if (i + 1u == AHCI_POLL_ITERS)
            return -ETIMEDOUT;
        ahci_relax();
    }

    cmd |= AHCI_PXCMD_FRE;
    if (w32(dev, pbase + AHCI_PX_CMD, cmd) < 0)
        return -EIO;
    cmd |= AHCI_PXCMD_ST;
    if (w32(dev, pbase + AHCI_PX_CMD, cmd) < 0)
        return -EIO;
    return 0;
}

static void ahci_abort_faulted(ahci_dev_t *dev)
{
    if (!dev)
        return;
    dev->faulted = 1;
    dev->initialized = 0;
    if (dev->sdk && dev->sdk->mmio_mapped && dev->port_base)
        (void)ahci_port_stop(dev, dev->port_base);
}

/*
 * Inspect one issued command slot.  Returns 1 when the HBA cleared PxCI,
 * 0 while it is still busy, -EIO for a task-file/descriptor error, or
 * -ENODEV when the controller registers could not be read (caller aborts).
 */
static int ahci_cmd_status(ahci_dev_t *dev, uint32_t pbase)
{
    uint32_t ci = 0, pis = 0;

    if (r32(dev, pbase + AHCI_PX_CI, &ci) < 0 ||
        r32(dev, pbase + AHCI_PX_IS, &pis) < 0)
        return -ENODEV;

    if (pis & AHCI_PXIS_TFES)
    {
        (void)w32(dev, pbase + AHCI_PX_IS, pis);
        return -EIO;
    }
    if (!(ci & 1u))
    {
        uint32_t tfd = 0;
        (void)r32(dev, pbase + AHCI_PX_TFD, &tfd);
        (void)w32(dev, pbase + AHCI_PX_IS, pis);
        if (tfd & AHCI_PXTFD_ERR)
            return -EIO;
        return 1;
    }
    return 0;
}

static int ahci_issue_cmd(ahci_dev_t *dev, const ahci_fis_h2d_t *fis,
                          int is_write, uint64_t data_pa, uint32_t bytes)
{
    if (!dev || !dev->meta_dma.virt || dev->faulted)
        return -EIO;
    if (bytes > 0 && (!dev->s64a && data_pa > 0xFFFFFFFFULL))
        return -EINVAL;

    const uint32_t pbase = dev->port_base;

    /* Wait until drive is not BSY / DRQ. */
    for (uint32_t i = 0; i < AHCI_POLL_ITERS; i++)
    {
        uint32_t tfd = 0;
        if (r32(dev, pbase + AHCI_PX_TFD, &tfd) < 0)
            return -EIO;
        if (!(tfd & (AHCI_PXTFD_BSY | AHCI_PXTFD_DRQ)))
            break;
        if (i + 1u == AHCI_POLL_ITERS)
        {
            dev->io_errors++;
            ahci_abort_faulted(dev);
            return -ETIMEDOUT;
        }
        ahci_relax();
    }

    /* Populate Command Table (meta_dma + 0x1000) & PRDT (+0x80). */
    uint8_t *ct = (uint8_t *)dev->meta_dma.virt + AHCI_PAGE_SIZE;
    memset(ct, 0, 0x80u + AHCI_MAX_PRDS * sizeof(ahci_prdt_entry_t));
    memcpy(ct, fis, sizeof(*fis));

    uint16_t prdtl = 0;
    if (bytes > 0)
    {
        ahci_prdt_entry_t *prdt = (ahci_prdt_entry_t *)(ct + 0x80u);
        uint32_t rem = bytes;
        uint64_t pa = data_pa;
        while (rem > 0)
        {
            if (prdtl >= AHCI_MAX_PRDS)
                return -ERANGE;
            uint32_t chunk = rem > AHCI_PAGE_SIZE ? AHCI_PAGE_SIZE : rem;
            prdt[prdtl].dba  = (uint32_t)(pa & 0xFFFFFFFFu);
            prdt[prdtl].dbau = (uint32_t)(pa >> 32);
            prdt[prdtl].rsvd = 0;
            prdt[prdtl].dbc  = (chunk - 1u) | (rem <= chunk ? (1u << 31) : 0u);
            pa += chunk;
            rem -= chunk;
            prdtl++;
        }
    }

    /* Populate Command Header slot 0 (meta_dma + 0x000). */
    ahci_cmd_hdr_t *hdr = (ahci_cmd_hdr_t *)dev->meta_dma.virt;
    memset(hdr, 0, sizeof(*hdr));
    hdr->flags = (uint16_t)((sizeof(ahci_fis_h2d_t) / 4u) |
                            (is_write ? (1u << 6) : 0u));
    hdr->prdtl = prdtl;
    hdr->prdbc = 0;
    const uint64_t ct_pa = dev->meta_dma.phys + AHCI_PAGE_SIZE;
    hdr->ctba  = (uint32_t)(ct_pa & 0xFFFFFFFFu);
    hdr->ctbau = (uint32_t)(ct_pa >> 32);

    /* Clear pending port interrupts, unmask, then issue slot 0 (PxCI bit 0). */
    (void)w32(dev, pbase + AHCI_PX_IS, 0xFFFFFFFFu);
    ahci_irq_ack(dev);
    ahci_mb_release();
    if (w32(dev, pbase + AHCI_PX_CI, 1u) < 0)
    {
        dev->io_errors++;
        ahci_abort_faulted(dev);
        return -EIO;
    }

    int st = 0;
    for (uint32_t s = 0; s < AHCI_CMD_FAST_SPINS; s++)
    {
        st = ahci_cmd_status(dev, pbase);
        if (st != 0)
            break;
        ahci_relax();
    }
    for (uint32_t w = 0; st == 0 && w < AHCI_MAX_IRQ_WAITS; w++)
    {
        st = ahci_cmd_status(dev, pbase);
        if (st != 0)
            break;
        if (!ahci_irq_wait(dev) && !dev->use_irq)
            break;
    }
    for (uint32_t i = 0; st == 0 && i < AHCI_POLL_ITERS; i++)
    {
        st = ahci_cmd_status(dev, pbase);
        if (st != 0)
            break;
        ahci_relax();
    }

    if (st == 1)
    {
        ahci_mb_acquire();
        ahci_irq_ack(dev);
        return 0;
    }
    if (st == -EIO)
    {
        dev->io_errors++;
        return -EIO;
    }
    if (st == -ENODEV)
    {
        dev->io_errors++;
        ahci_abort_faulted(dev);
        return -EIO;
    }

    dev->io_errors++;
    ahci_abort_faulted(dev);
    return -ETIMEDOUT;
}

int ahci_init(ahci_dev_t *dev, mupix_drv_ctx_t *sdk)
{
    if (!dev || !sdk)
        return -EINVAL;

    memset(dev, 0, sizeof(*dev));
    dev->sdk = sdk;
    dev->meta_dma.fd = -1;
    dev->bounce_dma.fd = -1;
    dev->use_irq = (sdk->info.irq != 0) ? 1u : 0u;

    if (sdk->info.mmio_size < 0x180u)
    {
        dev->dma_quiesced_ok = 1;
        return -ENODEV;
    }

    if (mupix_drv_mmio_map(sdk) < 0)
    {
        dev->dma_quiesced_ok = 1;
        return errno ? -errno : -EIO;
    }

    uint32_t cap = 0, ghc = 0, pi = 0, vs = 0, cap2 = 0;
    if (r32(dev, AHCI_REG_CAP, &cap) < 0 ||
        r32(dev, AHCI_REG_GHC, &ghc) < 0 ||
        r32(dev, AHCI_REG_PI, &pi) < 0 ||
        r32(dev, AHCI_REG_VS, &vs) < 0)
    {
        ahci_shutdown(dev);
        return -EIO;
    }

    if (cap == 0 || cap == 0xFFFFFFFFu || pi == 0)
    {
        ahci_shutdown(dev);
        return -ENODEV;
    }

    dev->cap = cap;
    dev->vs = vs;
    dev->s64a = (cap & (1u << 31)) ? 1u : 0u;

    /* BIOS/OS Handoff (AHCI 1.2+ CAP2.BOH). */
    if (r32(dev, AHCI_REG_CAP2, &cap2) == 0 && (cap2 & AHCI_CAP2_BOH))
    {
        uint32_t bohc = 0;
        if (r32(dev, AHCI_REG_BOHC, &bohc) == 0 && (bohc & AHCI_BOHC_BOS))
        {
            (void)w32(dev, AHCI_REG_BOHC, bohc | AHCI_BOHC_OOS);
            for (uint32_t i = 0; i < AHCI_POLL_ITERS; i++)
            {
                if (r32(dev, AHCI_REG_BOHC, &bohc) < 0)
                    break;
                if (!(bohc & (AHCI_BOHC_BOS | AHCI_BOHC_BB)))
                {
                    dev->bohc_done = 1;
                    break;
                }
                ahci_relax();
            }
        }
    }

    /* Enable AHCI mode (GHC.AE = 1). */
    if (!(ghc & AHCI_GHC_AE))
    {
        if (w32(dev, AHCI_REG_GHC, ghc | AHCI_GHC_AE) < 0)
        {
            ahci_shutdown(dev);
            return -EIO;
        }
    }

    /* Scan implemented ports for first active SATA ATA drive. */
    const uint32_t max_ports = (cap & 0x1Fu) + 1u;
    int found_port = -1;
    for (uint32_t p = 0; p < max_ports && p < 32u; p++)
    {
        if (!(pi & (1u << p)))
            continue;
        const uint32_t pb = AHCI_PORT_BASE(p);
        if (pb + 0x80u > sdk->info.mmio_size)
            continue;

        uint32_t ssts = 0, sig = 0;
        if (r32(dev, pb + AHCI_PX_SSTS, &ssts) < 0 ||
            r32(dev, pb + AHCI_PX_SIG, &sig) < 0)
            continue;

        const uint32_t det = ssts & 0x0Fu;
        const uint32_t ipm = (ssts >> 8) & 0x0Fu;
        if (det == 3u && ipm == 1u && sig == SATA_SIG_ATA)
        {
            found_port = (int)p;
            break;
        }
    }

    if (found_port < 0)
    {
        ahci_shutdown(dev);
        return -ENODEV;
    }

    dev->port = (uint32_t)found_port;
    dev->port_base = AHCI_PORT_BASE(dev->port);

    if (ahci_port_stop(dev, dev->port_base) < 0)
    {
        ahci_shutdown(dev);
        return -EIO;
    }

    if (mupix_drv_dma_alloc(sdk, 2u * AHCI_PAGE_SIZE, &dev->meta_dma) < 0 ||
        mupix_drv_dma_alloc(sdk, AHCI_BOUNCE_BYTES, &dev->bounce_dma) < 0)
    {
        ahci_shutdown(dev);
        return -ENOMEM;
    }
    memset(dev->meta_dma.virt, 0, 2u * AHCI_PAGE_SIZE);
    memset(dev->bounce_dma.virt, 0, AHCI_BOUNCE_BYTES);

    if (!dev->s64a &&
        (dev->meta_dma.phys > 0xFFFFFFFFULL || dev->bounce_dma.phys > 0xFFFFFFFFULL))
    {
        ahci_shutdown(dev);
        return -ENOMEM;
    }

    /* Mark DMA programmed BEFORE programming PxCLB/PxFB and starting port! */
    dev->dma_programmed = 1;

    const uint64_t cl_pa = dev->meta_dma.phys;
    const uint64_t fb_pa = dev->meta_dma.phys + 0x400ULL;
    if (w32(dev, dev->port_base + AHCI_PX_CLB, (uint32_t)cl_pa) < 0 ||
        w32(dev, dev->port_base + AHCI_PX_CLBU, (uint32_t)(cl_pa >> 32)) < 0 ||
        w32(dev, dev->port_base + AHCI_PX_FB, (uint32_t)fb_pa) < 0 ||
        w32(dev, dev->port_base + AHCI_PX_FBU, (uint32_t)(fb_pa >> 32)) < 0 ||
        w32(dev, dev->port_base + AHCI_PX_SERR, 0xFFFFFFFFu) < 0 ||
        w32(dev, dev->port_base + AHCI_PX_IS, 0xFFFFFFFFu) < 0 ||
        ahci_port_start(dev, dev->port_base) < 0)
    {
        ahci_shutdown(dev);
        return -EIO;
    }

    /* Enable completion/error interrupts only after the port is running. */
    if (dev->use_irq)
    {
        uint32_t ghc_now = 0;
        if (w32(dev, dev->port_base + AHCI_PX_IE, AHCI_PXIE_MASK) < 0 ||
            r32(dev, AHCI_REG_GHC, &ghc_now) < 0 ||
            w32(dev, AHCI_REG_GHC, ghc_now | AHCI_GHC_IE) < 0)
        {
            ahci_shutdown(dev);
            return -EIO;
        }
    }

    /* ATA IDENTIFY DEVICE (0xEC) -> 512 bytes into bounce_dma. */
    ahci_fis_h2d_t fis;
    memset(&fis, 0, sizeof(fis));
    fis.fis_type = AHCI_FIS_REG_H2D;
    fis.pmport_c = 0x80u;
    fis.command  = ATA_CMD_IDENTIFY;

    int rc = ahci_issue_cmd(dev, &fis, 0, dev->bounce_dma.phys, AHCI_SECTOR_SIZE);
    if (rc < 0)
    {
        ahci_shutdown(dev);
        return rc;
    }

    const uint16_t *id = (const uint16_t *)dev->bounce_dma.virt;
    copy_ata_string(dev->serial, sizeof(dev->serial), id + 10, 10);
    copy_ata_string(dev->model, sizeof(dev->model), id + 27, 20);

    dev->lba48 = (id[83] & (1u << 10)) ? 1u : 0u;
    dev->has_flush = 1u;
    dev->sector_size = AHCI_SECTOR_SIZE;
    if (dev->lba48)
    {
        dev->sector_count = (uint64_t)id[100] |
                            ((uint64_t)id[101] << 16) |
                            ((uint64_t)id[102] << 32) |
                            ((uint64_t)id[103] << 48);
    }
    else
    {
        dev->sector_count = (uint64_t)id[60] | ((uint64_t)id[61] << 16);
    }

    if (dev->sector_count == 0)
    {
        ahci_shutdown(dev);
        return -ENODEV;
    }

    dev->initialized = 1;
    return 0;
}

static int ahci_rw_phys(ahci_dev_t *dev, int is_write, uint64_t lba,
                        uint32_t sectors, uint64_t data_pa)
{
    if (!dev || !dev->initialized || dev->faulted)
        return -EIO;
    if (sectors == 0)
        return 0;
    if (data_pa == 0)
        return -EINVAL;
    if (is_write && dev->read_only)
        return -EROFS;
    if (lba > dev->sector_count || sectors > dev->sector_count - lba)
        return -ERANGE;

    const uint32_t max_sec = AHCI_BOUNCE_BYTES >> AHCI_SECTOR_SHIFT; /* 128 sectors = 64 KiB */
    uint32_t done = 0;

    while (done < sectors)
    {
        uint32_t chunk = sectors - done;
        if (chunk > max_sec)
            chunk = max_sec;
        if (!dev->lba48 && chunk > 255u)
            chunk = 255u;

        const uint64_t cur_lba = lba + done;
        const uint64_t cur_pa  = data_pa + ((uint64_t)done << AHCI_SECTOR_SHIFT);
        const uint32_t bytes   = chunk << AHCI_SECTOR_SHIFT;

        ahci_fis_h2d_t fis;
        memset(&fis, 0, sizeof(fis));
        fis.fis_type = AHCI_FIS_REG_H2D;
        fis.pmport_c = 0x80u;
        fis.device   = 1u << 6; /* LBA mode */
        fis.lba0     = (uint8_t)(cur_lba & 0xFFu);
        fis.lba1     = (uint8_t)((cur_lba >> 8) & 0xFFu);
        fis.lba2     = (uint8_t)((cur_lba >> 16) & 0xFFu);
        fis.countl   = (uint8_t)(chunk & 0xFFu);

        if (dev->lba48)
        {
            fis.command = is_write ? ATA_CMD_WRITE_DMA_EXT : ATA_CMD_READ_DMA_EXT;
            fis.lba3    = (uint8_t)((cur_lba >> 24) & 0xFFu);
            fis.lba4    = (uint8_t)((cur_lba >> 32) & 0xFFu);
            fis.lba5    = (uint8_t)((cur_lba >> 40) & 0xFFu);
            fis.counth  = (uint8_t)((chunk >> 8) & 0xFFu);
        }
        else
        {
            fis.command = is_write ? ATA_CMD_WRITE_DMA : ATA_CMD_READ_DMA;
            fis.device |= (uint8_t)((cur_lba >> 24) & 0x0Fu);
        }

        const int rc = ahci_issue_cmd(dev, &fis, is_write, cur_pa, bytes);
        if (rc < 0)
            return rc;

        done += chunk;
    }

    if (is_write)
        dev->writes_ok++;
    else
        dev->reads_ok++;
    return 0;
}

int ahci_read_phys(ahci_dev_t *dev, uint64_t lba, uint32_t sectors, uint64_t data_pa)
{
    return ahci_rw_phys(dev, 0, lba, sectors, data_pa);
}

int ahci_write_phys(ahci_dev_t *dev, uint64_t lba, uint32_t sectors, uint64_t data_pa)
{
    return ahci_rw_phys(dev, 1, lba, sectors, data_pa);
}

int ahci_read(ahci_dev_t *dev, uint64_t lba, uint32_t sectors, void *dst)
{
    if (!dev || !dev->initialized || dev->faulted)
        return -EIO;
    if (sectors == 0)
        return 0;
    if (!dst || !dev->bounce_dma.virt)
        return -EINVAL;
    if (lba > dev->sector_count || sectors > dev->sector_count - lba)
        return -ERANGE;

    const uint32_t max_sec = AHCI_BOUNCE_BYTES >> AHCI_SECTOR_SHIFT;
    uint8_t *out = (uint8_t *)dst;
    uint32_t done = 0;

    while (done < sectors)
    {
        uint32_t chunk = sectors - done;
        if (chunk > max_sec)
            chunk = max_sec;
        const int rc = ahci_read_phys(dev, lba + done, chunk, dev->bounce_dma.phys);
        if (rc < 0)
            return rc;
        ahci_mb_acquire();
        memcpy(out + ((size_t)done << AHCI_SECTOR_SHIFT), dev->bounce_dma.virt,
               (size_t)chunk << AHCI_SECTOR_SHIFT);
        done += chunk;
    }
    return 0;
}

int ahci_write(ahci_dev_t *dev, uint64_t lba, uint32_t sectors, const void *src)
{
    if (!dev || !dev->initialized || dev->faulted)
        return -EIO;
    if (sectors == 0)
        return 0;
    if (!src || !dev->bounce_dma.virt)
        return -EINVAL;
    if (dev->read_only)
        return -EROFS;
    if (lba > dev->sector_count || sectors > dev->sector_count - lba)
        return -ERANGE;

    const uint32_t max_sec = AHCI_BOUNCE_BYTES >> AHCI_SECTOR_SHIFT;
    const uint8_t *in = (const uint8_t *)src;
    uint32_t done = 0;

    while (done < sectors)
    {
        uint32_t chunk = sectors - done;
        if (chunk > max_sec)
            chunk = max_sec;
        memcpy(dev->bounce_dma.virt, in + ((size_t)done << AHCI_SECTOR_SHIFT),
               (size_t)chunk << AHCI_SECTOR_SHIFT);
        ahci_mb_release();
        const int rc = ahci_write_phys(dev, lba + done, chunk, dev->bounce_dma.phys);
        if (rc < 0)
            return rc;
        done += chunk;
    }
    return 0;
}

int ahci_flush(ahci_dev_t *dev)
{
    if (!dev || !dev->initialized || dev->faulted)
        return -EIO;

    ahci_fis_h2d_t fis;
    memset(&fis, 0, sizeof(fis));
    fis.fis_type = AHCI_FIS_REG_H2D;
    fis.pmport_c = 0x80u;
    fis.command  = dev->lba48 ? ATA_CMD_FLUSH_CACHE_EX : ATA_CMD_FLUSH_CACHE;

    const int rc = ahci_issue_cmd(dev, &fis, 0, 0, 0);
    if (rc == 0)
        dev->flushes_ok++;
    return rc;
}

void ahci_shutdown(ahci_dev_t *dev)
{
    if (!dev)
        return;

    const int was_init = dev->initialized;
    dev->initialized = 0;

    if (dev->sdk)
    {
        const int alive = mupix_drv_is_alive(dev->sdk);
        int quiesce_safe = 0;

        if (!dev->dma_programmed)
        {
            quiesce_safe = 1;
        }
        else if (alive && dev->sdk->mmio_mapped)
        {
            if (dev->port_base)
            {
                uint32_t ghc = 0;
                if (r32(dev, AHCI_REG_GHC, &ghc) == 0 && (ghc & AHCI_GHC_IE))
                    (void)w32(dev, AHCI_REG_GHC, ghc & ~AHCI_GHC_IE);
            }
            if (was_init && !dev->faulted)
            {
                dev->initialized = 1;
                (void)ahci_flush(dev);
                dev->initialized = 0;
            }
            if (ahci_port_stop(dev, dev->port_base) == 0)
                quiesce_safe = 1;
        }

        if (quiesce_safe && alive)
            dev->dma_quiesced_ok = (mupix_drv_dma_quiesce(dev->sdk) == 0) ? 1u : 0u;
        else if (!dev->dma_programmed)
            dev->dma_quiesced_ok = 1u;
        else
        {
            dev->dma_quiesced_ok = 0u;
            mupix_drv_release_unquiesced(dev->sdk);
        }

        if (dev->bounce_dma.fd >= 0)
            (void)mupix_drv_dma_free(dev->sdk, &dev->bounce_dma);
        if (dev->meta_dma.fd >= 0)
            (void)mupix_drv_dma_free(dev->sdk, &dev->meta_dma);
        (void)mupix_drv_mmio_unmap(dev->sdk);
    }

    dev->dma_programmed = 0;
}
