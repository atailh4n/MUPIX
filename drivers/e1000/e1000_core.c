// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * drivers/e1000/e1000_core.c - Standalone Intel e1000 / e1000e Ethernet
 * userspace driver core (MUPIX 0.8-D).
 *
 * Implements:
 *   - Hardware global reset (CTRL.RST) and interrupt masking (IMC)
 *   - MAC address discovery from RAL0/RAH0 with fallback to EEPROM (EERD)
 *     supporting both classic 8254x and newer 8257x/I217/I219 e1000e layouts
 *   - 32-entry RX ring + 16-entry TX ring over device-scoped DMA buffers
 *   - Synchronous TX with bounded timeout & fault isolation (never reuses an
 *     in-flight TX descriptor after timeout)
 *   - Non-blocking RX ring polling with error filtering and ring recycling
 *   - Strict DMA quarantine on failed hardware stop/reset or revoked claim
 */
#include "e1000_core.h"

#include <errno.h>
#include <string.h>

static inline void cpu_relax(void)
{
#if defined(__i386__) || defined(__x86_64__)
    __asm__ volatile("pause" ::: "memory");
#else
    __asm__ volatile("" ::: "memory");
#endif
}

static inline void dma_barrier(void)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

static int e1000_rd32(const e1000_dev_t *dev, uint32_t off, uint32_t *out)
{
    return mupix_drv_mmio_read32(dev->sdk, off, out);
}

static int e1000_wr32(const e1000_dev_t *dev, uint32_t off, uint32_t val)
{
    return mupix_drv_mmio_write32(dev->sdk, off, val);
}

/* Read ICR (clears all pending causes) and return what was pending. */
static uint32_t e1000_irq_cause(const e1000_dev_t *dev)
{
    uint32_t icr = 0;
    (void)e1000_rd32(dev, E1000_REG_ICR, &icr);
    return icr;
}

/*
 * True when a failed IRQ wait means interrupts will never work again for this
 * device (revoked capability or unsupported transport).  The kernel returns a
 * raw negative errno while libc/host wrappers return -1 and set errno.
 */
static int e1000_irq_unavailable(int wrc)
{
    if (wrc == -ENODEV || wrc == -ENOSYS || wrc == -EOPNOTSUPP)
        return 1;
    if (wrc == -1 && (errno == ENODEV || errno == ENOSYS ||
                      errno == EOPNOTSUPP))
        return 1;
    return 0;
}

/* Clear the pending hardware cause, then unmask kernel IRQ delivery. */
static void e1000_irq_ack(e1000_dev_t *dev)
{
    (void)e1000_irq_cause(dev);
    if (dev->use_irq && dev->sdk->info.irq != 0)
        (void)mupix_drv_irq_ack(dev->sdk);
}

/*
 * Wait one bounded IRQ slice.  Returns 1 when an interrupt was consumed, 0 on
 * timeout or once IRQ assistance has been permanently disabled for polling.
 */
static int e1000_irq_wait(e1000_dev_t *dev)
{
    if (!dev->use_irq || dev->sdk->info.irq == 0)
        return 0;

    uint32_t count = 0;
    const int wrc = mupix_drv_irq_wait(dev->sdk, E1000_IRQ_SLICE_MS, &count);

    if (wrc == 0)
    {
        dev->irq_misses = 0;
        dev->irq_events++;
        e1000_irq_ack(dev);
        return 1;
    }
    if (e1000_irq_unavailable(wrc))
    {
        dev->use_irq = 0;
        return 0;
    }
    if (++dev->irq_misses >= E1000_IRQ_MAX_MISSES)
        dev->use_irq = 0;
    return 0;
}

static int e1000_mac_is_valid(const uint8_t mac[6])
{
    int all_zero = 1;
    int all_ff = 1;

    if (mac[0] & 0x01u) /* Multicast / broadcast bit must not be set */
        return 0;
    for (int i = 0; i < 6; i++)
    {
        if (mac[i] != 0x00u)
            all_zero = 0;
        if (mac[i] != 0xFFu)
            all_ff = 0;
    }
    return !all_zero && !all_ff;
}

static int e1000_is_e1000e_eerd(uint16_t device_id)
{
    switch (device_id)
    {
    case 0x109Au: /* 82573L */
    case 0x10B9u: /* 82572EI */
    case 0x10D3u: /* 82574L (QEMU e1000e) */
    case 0x10F5u: /* 82567LM */
    case 0x1502u: /* 82579LM */
    case 0x1503u: /* 82579V */
    case 0x153Au: /* I217-LM */
    case 0x153Bu: /* I217-V */
    case 0x15B7u: /* I219-LM */
    case 0x15B8u: /* I219-V */
    case 0x15D7u: /* I219-LM (4) */
    case 0x15D8u: /* I219-V (4) */
    case 0x15E3u: /* I219-LM (6) */
    case 0x0D4Eu: /* I219-LM (10) */
    case 0x0D4Fu: /* I219-V (10) */
    case 0x15FBu: /* I219-LM (14) */
    case 0x15FCu: /* I219-V (14) */
    case 0x1A1Cu: /* I219-LM (17) */
    case 0x1A1Du: /* I219-V (17) */
    case 0x550Au: /* I219-LM (22) */
    case 0x550Bu: /* I219-V (22) */
        return 1;
    default:
        return 0;
    }
}

static int e1000_read_eeprom_mode(const e1000_dev_t *dev, uint8_t word_addr,
                                  int e1000e_mode, uint16_t *out)
{
    const uint32_t shift = e1000e_mode ? E1000_EERD_ADDR_SHIFT_E1000E
                                       : E1000_EERD_ADDR_SHIFT_8254X;
    const uint32_t done_bit = e1000e_mode ? E1000_EERD_DONE_E1000E
                                          : E1000_EERD_DONE_8254X;
    const uint32_t cmd = E1000_EERD_START | ((uint32_t)word_addr << shift);

    if (e1000_wr32(dev, E1000_REG_EERD, cmd) < 0)
        return -EIO;

    const uint32_t limit = E1000_POLL_ITERS < 64000u ? E1000_POLL_ITERS : 64000u;
    for (uint32_t i = 0; i < limit; i++)
    {
        uint32_t v = 0;
        if (e1000_rd32(dev, E1000_REG_EERD, &v) < 0)
            return -EIO;
        if (v & done_bit)
        {
            *out = (uint16_t)((v >> 16) & 0xFFFFu);
            return 0;
        }
        cpu_relax();
    }
    return -ETIMEDOUT;
}

static int e1000_read_mac(e1000_dev_t *dev)
{
    /* 1. Try RAL0/RAH0 first (pre-populated by UEFI/PXE/EEPROM autoload). */
    uint32_t ral = 0, rah = 0;
    if (e1000_rd32(dev, E1000_REG_RAL0, &ral) == 0 &&
        e1000_rd32(dev, E1000_REG_RAH0, &rah) == 0 &&
        (rah & E1000_RAH_AV) != 0)
    {
        uint8_t m[6];
        m[0] = (uint8_t)(ral & 0xFFu);
        m[1] = (uint8_t)((ral >> 8) & 0xFFu);
        m[2] = (uint8_t)((ral >> 16) & 0xFFu);
        m[3] = (uint8_t)((ral >> 24) & 0xFFu);
        m[4] = (uint8_t)(rah & 0xFFu);
        m[5] = (uint8_t)((rah >> 8) & 0xFFu);
        if (e1000_mac_is_valid(m))
        {
            memcpy(dev->mac, m, 6);
            return 0;
        }
    }

    /* 2. Fall back to EEPROM words 0..2 (preferring detected chip format). */
    const int prefer_e1000e = e1000_is_e1000e_eerd((uint16_t)dev->sdk->info.device_id);
    for (int attempt = 0; attempt < 2; attempt++)
    {
        const int mode = attempt == 0 ? prefer_e1000e : !prefer_e1000e;
        uint16_t w0 = 0, w1 = 0, w2 = 0;
        if (e1000_read_eeprom_mode(dev, 0, mode, &w0) == 0 &&
            e1000_read_eeprom_mode(dev, 1, mode, &w1) == 0 &&
            e1000_read_eeprom_mode(dev, 2, mode, &w2) == 0)
        {
            uint8_t m[6];
            m[0] = (uint8_t)(w0 & 0xFFu);
            m[1] = (uint8_t)(w0 >> 8);
            m[2] = (uint8_t)(w1 & 0xFFu);
            m[3] = (uint8_t)(w1 >> 8);
            m[4] = (uint8_t)(w2 & 0xFFu);
            m[5] = (uint8_t)(w2 >> 8);
            if (e1000_mac_is_valid(m))
            {
                memcpy(dev->mac, m, 6);
                return 0;
            }
        }
    }

    return -EIO;
}

static int e1000_hw_reset(e1000_dev_t *dev)
{
    uint32_t ctrl = 0;
    if (e1000_wr32(dev, E1000_REG_IMC, 0xFFFFFFFFu) < 0)
        return -EIO;
    if (e1000_wr32(dev, E1000_REG_RCTL, 0u) < 0)
        return -EIO;
    if (e1000_wr32(dev, E1000_REG_TCTL, 0u) < 0)
        return -EIO;

    if (e1000_rd32(dev, E1000_REG_CTRL, &ctrl) < 0)
        return -EIO;
    if (e1000_wr32(dev, E1000_REG_CTRL, ctrl | E1000_CTRL_RST) < 0)
        return -EIO;

    for (uint32_t i = 0; i < E1000_POLL_ITERS; i++)
    {
        uint32_t v = 0;
        if (e1000_rd32(dev, E1000_REG_CTRL, &v) < 0)
            return -EIO;
        if ((v & E1000_CTRL_RST) == 0)
        {
            /* Re-mask interrupts and clear pending causes after reset. */
            uint32_t icr = 0;
            (void)e1000_wr32(dev, E1000_REG_IMC, 0xFFFFFFFFu);
            (void)e1000_rd32(dev, E1000_REG_ICR, &icr);
            return 0;
        }
        cpu_relax();
    }
    return -ETIMEDOUT;
}

static int e1000_quiesce_hw(e1000_dev_t *dev)
{
    if (!dev->sdk || !dev->sdk->mmio_mapped)
        return -ENODEV;

    /* Mask interrupts and halt RX/TX DMA engines first. */
    if (e1000_wr32(dev, E1000_REG_IMC, 0xFFFFFFFFu) < 0 ||
        e1000_wr32(dev, E1000_REG_RCTL, 0u) < 0 ||
        e1000_wr32(dev, E1000_REG_TCTL, 0u) < 0)
        return -EIO;

    if (e1000_hw_reset(dev) < 0)
        return -ETIMEDOUT;

    /* Confirm RX & TX engines really read back disabled after reset. */
    uint32_t rctl = 0, tctl = 0;
    if (e1000_rd32(dev, E1000_REG_RCTL, &rctl) < 0 ||
        e1000_rd32(dev, E1000_REG_TCTL, &tctl) < 0)
        return -EIO;
    if ((rctl & E1000_RCTL_EN) != 0 || (tctl & E1000_TCTL_EN) != 0)
        return -EIO;
    return 0;
}

int e1000_init(e1000_dev_t *dev, mupix_drv_ctx_t *sdk)
{
    if (!dev || !sdk)
        return -EINVAL;
    memset(dev, 0, sizeof(*dev));
    dev->sdk = sdk;
    /*
     * Safe default: the claim is not released normally until this driver has
     * actually proven that the hardware stopped DMA.  A successful quiesce
     * flips this to 1; every failure leaves it 0 so the caller's release
     * quarantines the device's frames instead of handing them back to the PMM.
     */
    dev->dma_quiesced_ok = 0;
    dev->use_irq = (sdk->info.irq != 0) ? 1u : 0u;

    if (sdk->info.mmio_size < 0x6000u)
        return -ENODEV;
    if (mupix_drv_mmio_map(sdk) < 0)
        return -EIO;

    /* Read MAC before reset in case reset clears RAL0/RAH0 without autoload. */
    int have_pre_mac = (e1000_read_mac(dev) == 0);

    int rc = e1000_hw_reset(dev);
    if (rc < 0)
        goto fail;

    /* Bring link up (SLU + ASDE, clear VME). */
    uint32_t ctrl = 0;
    if (e1000_rd32(dev, E1000_REG_CTRL, &ctrl) < 0)
        goto fail;
    ctrl |= E1000_CTRL_SLU | E1000_CTRL_ASDE | E1000_CTRL_FD;
    ctrl &= ~E1000_CTRL_VME;
    if (e1000_wr32(dev, E1000_REG_CTRL, ctrl) < 0)
        goto fail;

    if (!have_pre_mac)
    {
        rc = e1000_read_mac(dev);
        if (rc < 0)
            goto fail;
    }

    /* Program unicast MAC into RAL0/RAH0 and clear the Multicast Table Array. */
    const uint32_t ral = (uint32_t)dev->mac[0] |
                         ((uint32_t)dev->mac[1] << 8) |
                         ((uint32_t)dev->mac[2] << 16) |
                         ((uint32_t)dev->mac[3] << 24);
    const uint32_t rah = (uint32_t)dev->mac[4] |
                         ((uint32_t)dev->mac[5] << 8) |
                         E1000_RAH_AV;
    if (e1000_wr32(dev, E1000_REG_RAL0, ral) < 0 ||
        e1000_wr32(dev, E1000_REG_RAH0, rah) < 0)
        goto fail;

    for (uint32_t i = 0; i < E1000_MTA_COUNT; i++)
    {
        if (e1000_wr32(dev, E1000_REG_MTA + i * 4u, 0u) < 0)
            goto fail;
    }

    /* Allocate page-aligned RX/TX descriptor rings and packet buffer pools. */
    if (mupix_drv_dma_alloc(sdk, 4096u, &dev->rx_ring_dma) < 0 ||
        mupix_drv_dma_alloc(sdk, E1000_NUM_RX_DESC * E1000_DESC_BUF_SIZE,
                            &dev->rx_bufs_dma) < 0 ||
        mupix_drv_dma_alloc(sdk, 4096u, &dev->tx_ring_dma) < 0 ||
        mupix_drv_dma_alloc(sdk, E1000_NUM_TX_DESC * E1000_DESC_BUF_SIZE,
                            &dev->tx_bufs_dma) < 0)
    {
        rc = -ENOMEM;
        goto fail;
    }

    memset(dev->rx_ring_dma.virt, 0, dev->rx_ring_dma.size);
    memset(dev->rx_bufs_dma.virt, 0, dev->rx_bufs_dma.size);
    memset(dev->tx_ring_dma.virt, 0, dev->tx_ring_dma.size);
    memset(dev->tx_bufs_dma.virt, 0, dev->tx_bufs_dma.size);

    e1000_rx_desc_t *rxd = (e1000_rx_desc_t *)dev->rx_ring_dma.virt;
    for (uint32_t i = 0; i < E1000_NUM_RX_DESC; i++)
        rxd[i].addr = dev->rx_bufs_dma.phys + (uint64_t)i * E1000_DESC_BUF_SIZE;

    e1000_tx_desc_t *txd = (e1000_tx_desc_t *)dev->tx_ring_dma.virt;
    for (uint32_t i = 0; i < E1000_NUM_TX_DESC; i++)
    {
        txd[i].addr = dev->tx_bufs_dma.phys + (uint64_t)i * E1000_DESC_BUF_SIZE;
        txd[i].status = E1000_TXD_STAT_DD;
    }
    dma_barrier();

    /* From this point onward hardware holds DMA addresses; require quiesce. */
    dev->dma_programmed = 1;
    dev->dma_quiesced_ok = 0;

    /* Program RX ring registers. */
    if (e1000_wr32(dev, E1000_REG_RDBAL, (uint32_t)(dev->rx_ring_dma.phys & 0xFFFFFFFFu)) < 0 ||
        e1000_wr32(dev, E1000_REG_RDBAH, (uint32_t)(dev->rx_ring_dma.phys >> 32)) < 0 ||
        e1000_wr32(dev, E1000_REG_RDLEN, E1000_NUM_RX_DESC * (uint32_t)sizeof(e1000_rx_desc_t)) < 0 ||
        e1000_wr32(dev, E1000_REG_RDH, 0u) < 0 ||
        e1000_wr32(dev, E1000_REG_RDT, E1000_NUM_RX_DESC - 1u) < 0)
    {
        rc = -EIO;
        goto fail;
    }

    /* Program TX ring registers. */
    if (e1000_wr32(dev, E1000_REG_TDBAL, (uint32_t)(dev->tx_ring_dma.phys & 0xFFFFFFFFu)) < 0 ||
        e1000_wr32(dev, E1000_REG_TDBAH, (uint32_t)(dev->tx_ring_dma.phys >> 32)) < 0 ||
        e1000_wr32(dev, E1000_REG_TDLEN, E1000_NUM_TX_DESC * (uint32_t)sizeof(e1000_tx_desc_t)) < 0 ||
        e1000_wr32(dev, E1000_REG_TDH, 0u) < 0 ||
        e1000_wr32(dev, E1000_REG_TDT, 0u) < 0 ||
        e1000_wr32(dev, E1000_REG_TIPG, E1000_TIPG_DEFAULT) < 0)
    {
        rc = -EIO;
        goto fail;
    }

    dev->rx_cur = 0;
    dev->tx_tail = 0;
    dev->rctl_val = E1000_RCTL_EN | E1000_RCTL_BAM |
                    E1000_RCTL_BSIZE_2048 | E1000_RCTL_SECRC;

    const uint32_t tctl = E1000_TCTL_EN | E1000_TCTL_PSP |
                          E1000_TCTL_CT_VAL | E1000_TCTL_COLD_FD;

    if (e1000_wr32(dev, E1000_REG_RCTL, dev->rctl_val) < 0 ||
        e1000_wr32(dev, E1000_REG_TCTL, tctl) < 0)
    {
        rc = -EIO;
        goto fail;
    }

    /* Enable RX/TX completion, link-change and error interrupts last, once
     * the rings are live; IMC in e1000_hw_reset() masked them until now. */
    if (dev->use_irq)
    {
        (void)e1000_irq_cause(dev);
        if (e1000_wr32(dev, E1000_REG_IMS, E1000_IRQ_MASK) < 0)
        {
            rc = -EIO;
            goto fail;
        }
    }

    dev->initialized = 1;
    return 0;

fail:
    /*
     * Single cleanup ladder.  e1000_shutdown() quiesces the hardware or
     * releases the claim UNQUIESCED (kernel quarantine); there is no exit
     * that unmaps MMIO while leaving bus mastering unaccounted for.
     */
    e1000_shutdown(dev);
    return rc < 0 ? rc : -EIO;
}

int e1000_send_frame(e1000_dev_t *dev, const void *frame, size_t len)
{
    if (!dev || !dev->initialized || !frame)
        return -EINVAL;
    if (dev->faulted)
        return -EIO;
    if (len < NET_V2_MIN_FRAME_BYTES || len > NET_V2_MAX_FRAME_BYTES)
        return -ERANGE;
    if (!mupix_drv_is_alive(dev->sdk))
    {
        dev->faulted = 1;
        return -ENODEV;
    }

    const uint32_t idx = dev->tx_tail;
    volatile e1000_tx_desc_t *txd =
        (volatile e1000_tx_desc_t *)dev->tx_ring_dma.virt + idx;
    uint8_t *tx_buf = (uint8_t *)dev->tx_bufs_dma.virt +
                      (size_t)idx * E1000_DESC_BUF_SIZE;

    if ((txd->status & E1000_TXD_STAT_DD) == 0)
        return -EBUSY;

    memcpy(tx_buf, frame, len);

    txd->addr = dev->tx_bufs_dma.phys + (uint64_t)idx * E1000_DESC_BUF_SIZE;
    txd->length = (uint16_t)len;
    txd->cso = 0;
    txd->css = 0;
    txd->special = 0;
    txd->status = 0;
    txd->cmd = E1000_TXD_CMD_EOP | E1000_TXD_CMD_IFCS | E1000_TXD_CMD_RS;
    dma_barrier();

    const uint32_t next = (idx + 1u) % E1000_NUM_TX_DESC;
    dev->tx_tail = next;

    /* Clear stale causes and unmask before the descriptor becomes visible. */
    e1000_irq_ack(dev);
    if (e1000_wr32(dev, E1000_REG_TDT, next) < 0)
    {
        dev->faulted = 1;
        return -EIO;
    }

    int done = 0;
    for (uint32_t s = 0; s < E1000_TX_FAST_SPINS; s++)
    {
        dma_barrier();
        if ((txd->status & E1000_TXD_STAT_DD) != 0)
        {
            done = 1;
            break;
        }
    }
    for (uint32_t w = 0; !done && w < E1000_MAX_IRQ_WAITS; w++)
    {
        dma_barrier();
        if ((txd->status & E1000_TXD_STAT_DD) != 0)
        {
            done = 1;
            break;
        }
        if (!mupix_drv_is_alive(dev->sdk))
        {
            dev->faulted = 1;
            return -ENODEV;
        }
        if (!e1000_irq_wait(dev) && !dev->use_irq)
            break;
    }
    for (uint32_t i = 0; !done && i < E1000_POLL_ITERS; i++)
    {
        dma_barrier();
        if ((txd->status & E1000_TXD_STAT_DD) != 0)
        {
            done = 1;
            break;
        }
        if ((i & 0x3FFu) == 0x3FFu && !mupix_drv_is_alive(dev->sdk))
        {
            dev->faulted = 1;
            return -ENODEV;
        }
        cpu_relax();
    }

    if (done)
    {
        e1000_irq_ack(dev);
        return 0;
    }

    /* Never reuse an in-flight TX descriptor on timeout: fault & attempt reset. */
    dev->faulted = 1;
    (void)e1000_quiesce_hw(dev);
    return -ETIMEDOUT;
}

int e1000_recv_frame(e1000_dev_t *dev, void *buf, size_t cap, size_t *len_out)
{
    if (!dev || !dev->initialized || !buf || !len_out)
        return -EINVAL;
    if (dev->faulted)
        return -EIO;
    if (!mupix_drv_is_alive(dev->sdk))
    {
        dev->faulted = 1;
        return -ENODEV;
    }

    /* Loop at most one full ring to skip errored or truncated descriptors. */
    int irq_polled = 0;
    for (uint32_t tries = 0; tries < E1000_NUM_RX_DESC; tries++)
    {
        const uint32_t idx = dev->rx_cur;
        volatile e1000_rx_desc_t *rxd =
            (volatile e1000_rx_desc_t *)dev->rx_ring_dma.virt + idx;

        dma_barrier();
        const uint8_t status = rxd->status;
        if ((status & E1000_RXD_STAT_DD) == 0)
        {
            /* Stay non-blocking: consume at most one pending completion IRQ
             * and re-check the descriptor once before reporting -EAGAIN. */
            if (!irq_polled && dev->use_irq && dev->sdk->info.irq != 0)
            {
                irq_polled = 1;
                uint32_t count = 0;
                const int wrc = mupix_drv_irq_wait(dev->sdk, 0, &count);
                if (wrc == 0)
                {
                    dev->irq_events++;
                    e1000_irq_ack(dev);
                    continue;
                }
                if (e1000_irq_unavailable(wrc))
                    dev->use_irq = 0;
            }
            return -EAGAIN;
        }

        const uint8_t errors = rxd->errors;
        const uint16_t raw_len = rxd->length;
        const uint8_t *rx_buf = (const uint8_t *)dev->rx_bufs_dma.virt +
                                (size_t)idx * E1000_DESC_BUF_SIZE;

        int deliver = 0;
        size_t copy_len = 0;
        int err_rc = 0;

        if ((status & E1000_RXD_STAT_EOP) != 0 && errors == 0 &&
            raw_len >= NET_V2_MIN_FRAME_BYTES &&
            raw_len <= E1000_DESC_BUF_SIZE)
        {
            if (raw_len > cap)
            {
                err_rc = -ERANGE;
            }
            else
            {
                memcpy(buf, rx_buf, raw_len);
                copy_len = raw_len;
                deliver = 1;
            }
        }

        /* Recycle descriptor back to hardware and advance RDT. */
        rxd->length = 0;
        rxd->checksum = 0;
        rxd->errors = 0;
        rxd->special = 0;
        rxd->status = 0;
        dma_barrier();

        dev->rx_cur = (idx + 1u) % E1000_NUM_RX_DESC;
        if (e1000_wr32(dev, E1000_REG_RDT, idx) < 0)
        {
            dev->faulted = 1;
            return -EIO;
        }
        e1000_irq_ack(dev);

        if (err_rc < 0)
            return err_rc;
        if (deliver)
        {
            *len_out = copy_len;
            return 0;
        }
    }

    return -EAGAIN;
}

int e1000_set_promisc(e1000_dev_t *dev, int enable)
{
    if (!dev || !dev->initialized)
        return -EINVAL;
    if (dev->faulted)
        return -EIO;
    if (!mupix_drv_is_alive(dev->sdk))
    {
        dev->faulted = 1;
        return -ENODEV;
    }

    uint32_t rctl = dev->rctl_val;
    if (enable)
        rctl |= E1000_RCTL_UPE | E1000_RCTL_MPE;
    else
        rctl &= ~(E1000_RCTL_UPE | E1000_RCTL_MPE);

    if (e1000_wr32(dev, E1000_REG_RCTL, rctl) < 0)
    {
        dev->faulted = 1;
        return -EIO;
    }
    dev->rctl_val = rctl;
    dev->promisc = enable ? 1u : 0u;
    return 0;
}

uint32_t e1000_query_flags(const e1000_dev_t *dev)
{
    uint32_t flags = 0;
    uint32_t st = 0;

    if (!dev || !dev->initialized || !dev->sdk || !dev->sdk->mmio_mapped)
        return 0;
    if (e1000_rd32(dev, E1000_REG_STATUS, &st) == 0)
    {
        if (st & E1000_STATUS_LU)
            flags |= NET_V2_FLAG_LINK_UP;
        if (st & E1000_STATUS_FD)
            flags |= NET_V2_FLAG_FULL_DUPLEX;
        const uint32_t spd = st & E1000_STATUS_SPEED_MASK;
        if (spd == E1000_STATUS_SPEED_100)
            flags |= NET_V2_FLAG_100MBPS;
        else if (spd >= E1000_STATUS_SPEED_1000)
            flags |= NET_V2_FLAG_1000MBPS;
    }
    if (dev->promisc)
        flags |= NET_V2_FLAG_PROMISC;
    return flags;
}

void e1000_shutdown(e1000_dev_t *dev)
{
    if (!dev || !dev->sdk)
        return;

    /*
     * Single exit contract: either the hardware is proven quiesced, or the
     * claim is released UNQUIESCED so the kernel quarantines its DMA frames.
     * dma_programmed is bookkeeping only: a reset can leave bus mastering
     * possible even before the rings are programmed, so every exit attempts
     * the hardware stop, not just the post-ring ones.
     */
    int quiesced = 0;
    if (dev->sdk->mmio_mapped && mupix_drv_is_alive(dev->sdk) &&
        e1000_quiesce_hw(dev) == 0)
        quiesced = 1;

    if (quiesced && mupix_drv_dma_quiesce(dev->sdk) == 0)
    {
        dev->dma_quiesced_ok = 1;
    }
    else
    {
        /*
         * Hardware stop failed, or the device was revoked while rings could
         * be live: release the claim UNQUIESCED BEFORE freeing DMA buffers
         * so the kernel quarantines all DMA frames out of PMM.
         */
        dev->dma_quiesced_ok = 0;
        mupix_drv_release_unquiesced(dev->sdk);
    }
    dev->dma_programmed = 0;

    (void)mupix_drv_dma_free(dev->sdk, &dev->tx_bufs_dma);
    (void)mupix_drv_dma_free(dev->sdk, &dev->tx_ring_dma);
    (void)mupix_drv_dma_free(dev->sdk, &dev->rx_bufs_dma);
    (void)mupix_drv_dma_free(dev->sdk, &dev->rx_ring_dma);
    (void)mupix_drv_mmio_unmap(dev->sdk);
    dev->initialized = 0;
}
