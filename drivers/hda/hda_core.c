// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * drivers/hda/hda_core.c - Standalone Intel HD Audio (HDA 1.0a) userspace
 * driver core (MUPIX 0.8-D).
 *
 * Implements:
 *   - HDA controller reset (GCTL.CRST) and codec discovery (STATESTS)
 *   - CORB/RIRB DMA command/response rings with dynamic size capability decode
 *   - Codec topology walk (Root -> Audio Function Group -> DAC + Output Pin),
 *     D0 power-on, stream format 48 kHz / 16-bit / stereo (0x0011), EAPD
 *     enable (laptop internal speakers), and amplifier gain/mute control
 *   - Output Stream 0 Buffer Descriptor List (BDL) cyclic DMA ring
 *   - Strict DMA quarantine on failed controller reset or revoked claim
 */
#include "hda_core.h"

#include <errno.h>
#include <string.h>

#ifndef HDA_IRQ_SLICE_MS
#define HDA_IRQ_SLICE_MS 2u
#endif
#ifndef HDA_MAX_IRQ_WAITS
#define HDA_MAX_IRQ_WAITS 2500u
#endif
#ifndef HDA_IRQ_MAX_MISSES
#define HDA_IRQ_MAX_MISSES 8u
#endif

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

static int hda_rd8(const hda_dev_t *dev, uint32_t off, uint8_t *out)
{
    return mupix_drv_mmio_read8(dev->sdk, off, out);
}

static int hda_wr8(const hda_dev_t *dev, uint32_t off, uint8_t val)
{
    return mupix_drv_mmio_write8(dev->sdk, off, val);
}

static int hda_rd16(const hda_dev_t *dev, uint32_t off, uint16_t *out)
{
    return mupix_drv_mmio_read16(dev->sdk, off, out);
}

static int hda_wr16(const hda_dev_t *dev, uint32_t off, uint16_t val)
{
    return mupix_drv_mmio_write16(dev->sdk, off, val);
}

static int hda_rd32(const hda_dev_t *dev, uint32_t off, uint32_t *out)
{
    return mupix_drv_mmio_read32(dev->sdk, off, out);
}

static int hda_wr32(const hda_dev_t *dev, uint32_t off, uint32_t val)
{
    return mupix_drv_mmio_write32(dev->sdk, off, val);
}

/*
 * True when a failed IRQ wait means interrupts will never work again for this
 * device (revoked capability or unsupported transport).  The kernel returns a
 * raw negative errno while libc/host wrappers return -1 and set errno.
 */
static int hda_irq_unavailable(int wrc)
{
    if (wrc == -ENODEV || wrc == -ENOSYS || wrc == -EOPNOTSUPP)
        return 1;
    if (wrc == -1 && (errno == ENODEV || errno == ENOSYS ||
                      errno == EOPNOTSUPP))
        return 1;
    return 0;
}

/*
 * Clear the controller interrupt status and its RIRB source, drain one
 * already-delivered edge, then unmask kernel IRQ delivery.
 */
static void hda_irq_ack(hda_dev_t *dev)
{
    uint32_t sts = 0;

    (void)hda_wr8(dev, HDA_REG_RIRBSTS, HDA_RIRBSTS_RINTFL);
    if (hda_rd32(dev, HDA_REG_INTSTS, &sts) == 0 && sts != 0)
        (void)hda_wr32(dev, HDA_REG_INTSTS, sts);
    if (dev->use_irq && dev->sdk->info.irq != 0)
    {
        uint32_t count = 0;
        /* Non-blocking drain of a stale edge so later waits stay truthful. */
        (void)mupix_drv_irq_wait(dev->sdk, 0, &count);
        (void)mupix_drv_irq_ack(dev->sdk);
    }
}

/*
 * Wait one bounded IRQ slice.  Returns 1 when an interrupt was consumed, 0 on
 * timeout or once IRQ assistance has been permanently disabled for polling.
 */
static int hda_irq_wait(hda_dev_t *dev)
{
    if (!dev->use_irq || dev->sdk->info.irq == 0)
        return 0;

    uint32_t count = 0;
    const int wrc = mupix_drv_irq_wait(dev->sdk, HDA_IRQ_SLICE_MS, &count);

    if (wrc == 0)
    {
        dev->irq_misses = 0;
        dev->irq_events++;
        hda_irq_ack(dev);
        return 1;
    }
    if (hda_irq_unavailable(wrc))
    {
        dev->use_irq = 0;
        return 0;
    }
    if (++dev->irq_misses >= HDA_IRQ_MAX_MISSES)
        dev->use_irq = 0;
    return 0;
}

static int hda_wait_gctl_crst(const hda_dev_t *dev, uint32_t want)
{
    for (uint32_t i = 0; i < HDA_POLL_ITERS; i++)
    {
        uint32_t gctl = 0;
        if (hda_rd32(dev, HDA_REG_GCTL, &gctl) < 0)
            return -EIO;
        if ((gctl & HDA_GCTL_CRST) == want)
            return 0;
        cpu_relax();
    }
    return -ETIMEDOUT;
}

static int hda_controller_reset(hda_dev_t *dev)
{
    uint32_t gctl = 0;
    if (hda_rd32(dev, HDA_REG_GCTL, &gctl) < 0)
        return -EIO;

    /* Enter controller reset (CRST = 0). */
    if (hda_wr32(dev, HDA_REG_GCTL, gctl & ~HDA_GCTL_CRST) < 0)
        return -EIO;
    if (hda_wait_gctl_crst(dev, 0u) < 0)
        return -ETIMEDOUT;

    /* Exit controller reset (CRST = 1). */
    if (hda_wr32(dev, HDA_REG_GCTL, (gctl | HDA_GCTL_CRST)) < 0)
        return -EIO;
    if (hda_wait_gctl_crst(dev, HDA_GCTL_CRST) < 0)
        return -ETIMEDOUT;

    /* Mask controller interrupts (polling driver). */
    (void)hda_wr32(dev, HDA_REG_INTCTL, 0u);
    (void)hda_wr16(dev, HDA_REG_WAKEEN, 0u);
    return 0;
}

static int hda_pick_ring_size(uint8_t size_reg, uint8_t *code_out,
                              uint16_t *entries_out)
{
    const uint8_t cap = (uint8_t)(size_reg >> 4);
    if (cap & (1u << 2))
    {
        *code_out = 2u;
        *entries_out = 256u;
        return 0;
    }
    if (cap & (1u << 1))
    {
        *code_out = 1u;
        *entries_out = 16u;
        return 0;
    }
    if (cap & (1u << 0))
    {
        *code_out = 0u;
        *entries_out = 2u;
        return 0;
    }
    return -ENODEV;
}

static int hda_setup_corb_rirb(hda_dev_t *dev)
{
    /* Stop CORB and RIRB before programming base addresses. */
    if (hda_wr8(dev, HDA_REG_CORBCTL, 0u) < 0 ||
        hda_wr8(dev, HDA_REG_RIRBCTL, 0u) < 0)
        return -EIO;

    for (uint32_t i = 0; i < HDA_POLL_ITERS; i++)
    {
        uint8_t cc = 0, rc = 0;
        if (hda_rd8(dev, HDA_REG_CORBCTL, &cc) < 0 ||
            hda_rd8(dev, HDA_REG_RIRBCTL, &rc) < 0)
            return -EIO;
        if ((cc & HDA_CORBCTL_RUN) == 0 && (rc & HDA_RIRBCTL_DMAEN) == 0)
            break;
        if (i + 1u == HDA_POLL_ITERS)
            return -ETIMEDOUT;
        cpu_relax();
    }

    uint8_t csize_reg = 0, rsize_reg = 0;
    uint8_t ccode = 0, rcode = 0;
    if (hda_rd8(dev, HDA_REG_CORBSIZE, &csize_reg) < 0 ||
        hda_rd8(dev, HDA_REG_RIRBSIZE, &rsize_reg) < 0)
        return -EIO;
    if (hda_pick_ring_size(csize_reg, &ccode, &dev->corb_entries) < 0 ||
        hda_pick_ring_size(rsize_reg, &rcode, &dev->rirb_entries) < 0)
        return -ENODEV;

    const uint64_t corb_pa = dev->corb_rirb_dma.phys;
    const uint64_t rirb_pa = dev->corb_rirb_dma.phys + 2048u;

    /* Program CORB size & base address. */
    if (hda_wr8(dev, HDA_REG_CORBSIZE, ccode) < 0 ||
        hda_wr32(dev, HDA_REG_CORBLBASE, (uint32_t)(corb_pa & 0xFFFFFFFFu)) < 0 ||
        hda_wr32(dev, HDA_REG_CORBUBASE, (uint32_t)(corb_pa >> 32)) < 0)
        return -EIO;

    /* Reset CORB read pointer (toggle CORBRPRST 1 -> 0 per HDA 1.0a 3.3.21). */
    if (hda_wr16(dev, HDA_REG_CORBRP, HDA_CORBRP_RST) < 0)
        return -EIO;
    for (uint32_t i = 0; i < HDA_POLL_ITERS; i++)
    {
        uint16_t rp = 0;
        if (hda_rd16(dev, HDA_REG_CORBRP, &rp) < 0)
            return -EIO;
        if (rp & HDA_CORBRP_RST)
            break;
        if (i + 1u == HDA_POLL_ITERS)
            return -ETIMEDOUT;
        cpu_relax();
    }
    if (hda_wr16(dev, HDA_REG_CORBRP, 0u) < 0)
        return -EIO;
    for (uint32_t i = 0; i < HDA_POLL_ITERS; i++)
    {
        uint16_t rp = 0;
        if (hda_rd16(dev, HDA_REG_CORBRP, &rp) < 0)
            return -EIO;
        if ((rp & HDA_CORBRP_RST) == 0)
            break;
        if (i + 1u == HDA_POLL_ITERS)
            return -ETIMEDOUT;
        cpu_relax();
    }
    if (hda_wr16(dev, HDA_REG_CORBWP, 0u) < 0)
        return -EIO;
    dev->corb_wp = 0;

    /* Program RIRB size, base address & reset RIRB write pointer. */
    if (hda_wr8(dev, HDA_REG_RIRBSIZE, rcode) < 0 ||
        hda_wr32(dev, HDA_REG_RIRBLBASE, (uint32_t)(rirb_pa & 0xFFFFFFFFu)) < 0 ||
        hda_wr32(dev, HDA_REG_RIRBUBASE, (uint32_t)(rirb_pa >> 32)) < 0 ||
        hda_wr16(dev, HDA_REG_RIRBWP, HDA_RIRBWP_RST) < 0 ||
        hda_wr16(dev, HDA_REG_RINTCNT, 1u) < 0)
        return -EIO;
    dev->rirb_rp = 0;

    /* Enable the response interrupt (and global IRQ) when one is delegated;
     * otherwise INTCTL stays masked and the RIRB is polled. */
    if (dev->use_irq &&
        hda_wr32(dev, HDA_REG_INTCTL, HDA_INTCTL_GIE | HDA_INTCTL_CIE) < 0)
        return -EIO;

    /* ARM the response ring before the command engine can produce a reply. */
    if (hda_wr8(dev, HDA_REG_RIRBSTS, HDA_RIRBSTS_RINTFL) < 0 ||
        hda_wr8(dev, HDA_REG_RIRBCTL, HDA_RIRBCTL_DMAEN | HDA_RIRBCTL_RINTCTL) < 0 ||
        hda_wr8(dev, HDA_REG_CORBCTL, HDA_CORBCTL_RUN) < 0)
        return -EIO;
    return 0;
}

/*
 * Drain new RIRB entries.  Returns 1 when a response for @codec was stored in
 * @resp_out, 0 when no response is available yet, or -EIO on a ring fault.
 */
static int hda_poll_response(hda_dev_t *dev, uint8_t codec, uint32_t *resp_out)
{
    uint16_t rirb_wp = 0;

    if (hda_rd16(dev, HDA_REG_RIRBWP, &rirb_wp) < 0)
        return -EIO;
    rirb_wp &= 0x00FFu;
    if (rirb_wp >= dev->rirb_entries)
        return -EIO;

    volatile hda_rirb_entry_t *rirb = (volatile hda_rirb_entry_t *)
        ((uint8_t *)dev->corb_rirb_dma.virt + 2048u);

    while (dev->rirb_rp != rirb_wp)
    {
        dev->rirb_rp = (uint16_t)((dev->rirb_rp + 1u) % dev->rirb_entries);
        dma_barrier();
        const uint32_t resp = rirb[dev->rirb_rp].resp;
        const uint32_t ex = rirb[dev->rirb_rp].resp_ex;
        /* RINTCNT is one. Acknowledge each consumed response, including
         * unsolicited ones, so the controller can fetch the next verb. */
        if (hda_wr8(dev, HDA_REG_RIRBSTS, HDA_RIRBSTS_RINTFL) < 0)
            return -EIO;
        /* Skip unsolicited responses (bit 4) and other codecs' responses. */
        if ((ex & (1u << 4)) != 0)
            continue;
        if ((ex & 0x0Fu) != (uint32_t)(codec & 0x0Fu))
            continue;
        if (resp_out)
            *resp_out = resp;
        return 1;
    }
    return 0;
}

int hda_send_verb(hda_dev_t *dev, uint8_t codec, uint8_t nid,
                  uint32_t verb_payload, uint32_t *resp_out)
{
    if (!dev || !dev->corb_rirb_dma.virt || dev->corb_entries == 0 ||
        dev->rirb_entries == 0)
        return -EINVAL;
    if (dev->faulted)
        return -EIO;
    if (!mupix_drv_is_alive(dev->sdk))
    {
        dev->faulted = 1;
        return -ENODEV;
    }

    const uint32_t verb = ((uint32_t)(codec & 0x0Fu) << 28) |
                          ((uint32_t)(nid & 0xFFu) << 20) |
                          (verb_payload & 0x000FFFFFu);

    uint32_t *corb = (uint32_t *)dev->corb_rirb_dma.virt;

    const uint16_t next_wp = (uint16_t)((dev->corb_wp + 1u) % dev->corb_entries);
    corb[next_wp] = verb;
    dma_barrier();

    /* Clear/arm the response interrupt before ringing the doorbell. */
    hda_irq_ack(dev);

    dev->corb_wp = next_wp;
    if (hda_wr16(dev, HDA_REG_CORBWP, next_wp) < 0)
    {
        dev->faulted = 1;
        return -EIO;
    }

    int st = 0;
    for (uint32_t w = 0; w < HDA_MAX_IRQ_WAITS && dev->use_irq; w++)
    {
        st = hda_poll_response(dev, codec, resp_out);
        if (st != 0)
            break;
        if (!hda_irq_wait(dev) && !dev->use_irq)
            break;
    }
    for (uint32_t i = 0; st == 0 && i < HDA_POLL_ITERS; i++)
    {
        st = hda_poll_response(dev, codec, resp_out);
        if (st != 0)
            break;
        cpu_relax();
    }

    if (st == 1)
    {
        hda_irq_ack(dev);
        return 0;
    }
    if (st < 0)
    {
        dev->faulted = 1;
        return -EIO;
    }

    dev->faulted = 1;
    return -ETIMEDOUT;
}

static int hda_apply_amp(hda_dev_t *dev, uint8_t nid, uint8_t max_steps,
                         uint8_t vol_0_to_100)
{
    uint32_t payload = (1u << 15) | (1u << 13) | (1u << 12); /* Out + Left + Right */
    if (vol_0_to_100 == 0)
    {
        payload |= (1u << 7); /* Mute */
    }
    else
    {
        const uint32_t steps = max_steps > 0 ? max_steps : 0x7Fu;
        uint32_t gain = ((uint32_t)vol_0_to_100 * steps + 50u) / 100u;
        if (gain > 0x7Fu)
            gain = 0x7Fu;
        payload |= (gain & 0x7Fu);
    }
    return hda_send_verb(dev, dev->codec_addr, nid,
                         HDA_VERB_SET_AMP_GAIN | payload, 0);
}

static int hda_probe_codec(hda_dev_t *dev, uint8_t codec)
{
    uint32_t root_cnt = 0;
    if (hda_send_verb(dev, codec, 0u,
                      HDA_VERB_GET_PARAM | HDA_PARAM_NODE_COUNT,
                      &root_cnt) < 0)
        return -EIO;

    const uint8_t fg_start = (uint8_t)((root_cnt >> 16) & 0xFFu);
    const uint8_t fg_num = (uint8_t)(root_cnt & 0xFFu);
    if (fg_num == 0)
        return -ENODEV;

    uint8_t afg = 0;
    for (uint8_t i = 0; i < fg_num; i++)
    {
        const uint8_t nid = (uint8_t)(fg_start + i);
        uint32_t fgt = 0;
        if (hda_send_verb(dev, codec, nid,
                          HDA_VERB_GET_PARAM | HDA_PARAM_FN_GROUP_TYPE,
                          &fgt) < 0)
            continue;
        if ((fgt & 0xFFu) == 0x01u)
        {
            afg = nid;
            break;
        }
    }
    if (afg == 0)
        return -ENODEV;

    /* Power on the Audio Function Group (D0). */
    (void)hda_send_verb(dev, codec, afg, HDA_VERB_SET_POWER_STATE | 0x00u, 0);

    uint32_t w_cnt = 0;
    if (hda_send_verb(dev, codec, afg,
                      HDA_VERB_GET_PARAM | HDA_PARAM_NODE_COUNT,
                      &w_cnt) < 0)
        return -EIO;
    const uint8_t w_start = (uint8_t)((w_cnt >> 16) & 0xFFu);
    const uint8_t w_num = (uint8_t)(w_cnt & 0xFFu);
    if (w_num == 0)
        return -ENODEV;

    uint8_t dac_nid = 0;
    uint8_t best_pin = 0;
    uint32_t best_pin_cap = 0;
    int best_pin_score = -1;

    for (uint8_t i = 0; i < w_num; i++)
    {
        const uint8_t nid = (uint8_t)(w_start + i);
        uint32_t wcap = 0;
        if (hda_send_verb(dev, codec, nid,
                          HDA_VERB_GET_PARAM | HDA_PARAM_AUDIO_WIDGET_CAP,
                          &wcap) < 0)
            continue;
        const uint8_t wtype = (uint8_t)((wcap >> 20) & 0x0Fu);

        if (wtype == HDA_WIDGET_AUD_OUT && dac_nid == 0)
        {
            dac_nid = nid;
        }
        else if (wtype == HDA_WIDGET_PIN_COMPLEX)
        {
            uint32_t pcap = 0;
            if (hda_send_verb(dev, codec, nid,
                              HDA_VERB_GET_PARAM | HDA_PARAM_PIN_CAP,
                              &pcap) < 0)
                continue;
            if ((pcap & HDA_PIN_CAP_OUT) == 0)
                continue;

            uint32_t cfg = 0;
            (void)hda_send_verb(dev, codec, nid, HDA_VERB_GET_CONFIG_DEFAULT, &cfg);
            const uint32_t port_conn = (cfg >> 30) & 0x3u;
            const uint32_t def_dev = (cfg >> 20) & 0xFu;

            int score = 1;
            if (port_conn != 1u) /* Physically present (not "no connection") */
                score += 10;
            if (def_dev == 0x1u) /* Built-in Speaker */
                score += 5;
            else if (def_dev == 0x2u || def_dev == 0x0u) /* Headphone / Line Out */
                score += 4;

            if (score > best_pin_score)
            {
                best_pin_score = score;
                best_pin = nid;
                best_pin_cap = pcap;
            }
        }
    }

    if (dac_nid == 0 || best_pin == 0)
        return -ENODEV;

    dev->codec_addr = codec;
    dev->afg_nid = afg;
    dev->dac_nid = dac_nid;
    dev->pin_nid = best_pin;

    /* Power on DAC and output Pin (D0). */
    (void)hda_send_verb(dev, codec, dac_nid, HDA_VERB_SET_POWER_STATE | 0x00u, 0);
    (void)hda_send_verb(dev, codec, best_pin, HDA_VERB_SET_POWER_STATE | 0x00u, 0);

    /* Configure DAC stream tag = 1, channel = 0, format = 48 kHz 16-bit stereo. */
    if (hda_send_verb(dev, codec, dac_nid,
                      HDA_VERB_SET_CONV_CHAN_STRM | (HDA_STREAM_TAG << 4), 0) < 0 ||
        hda_send_verb(dev, codec, dac_nid,
                      HDA_VERB_SET_STREAM_FMT | HDA_FMT_48K_16B_2CH, 0) < 0)
        return -EIO;

    /* If Pin has a connection list referencing dac_nid, select it explicitly. */
    uint32_t cl_len = 0;
    if (hda_send_verb(dev, codec, best_pin,
                      HDA_VERB_GET_PARAM | HDA_PARAM_CONN_LIST_LEN,
                      &cl_len) == 0)
    {
        const uint32_t nconn = cl_len & 0x7Fu;
        const int long_form = (cl_len & 0x80u) != 0;
        for (uint32_t idx = 0; idx < nconn && idx < 16u; idx++)
        {
            uint32_t entry = 0;
            const uint32_t grp = long_form ? (idx & ~1u) : (idx & ~3u);
            if (hda_send_verb(dev, codec, best_pin,
                              HDA_VERB_GET_CONN_LIST_ENTRY | grp, &entry) < 0)
                break;
            const uint32_t target = long_form
                                        ? ((entry >> ((idx & 1u) * 16u)) & 0xFFFFu)
                                        : ((entry >> ((idx & 3u) * 8u)) & 0xFFu);
            if (target == dac_nid)
            {
                (void)hda_send_verb(dev, codec, best_pin,
                                    HDA_VERB_SET_CONN_SELECT | idx, 0);
                break;
            }
        }
    }

    /* Enable Pin Output (and Headphone amp if advertised) + EAPD (laptop amps). */
    uint32_t pin_ctl = 0x40u; /* OUT_EN */
    if (best_pin_cap & HDA_PIN_CAP_HP)
        pin_ctl |= 0x80u; /* HP_EN */
    if (hda_send_verb(dev, codec, best_pin,
                      HDA_VERB_SET_PIN_WIDGET_CTL | pin_ctl, 0) < 0)
        return -EIO;
    if (best_pin_cap & HDA_PIN_CAP_EAPD)
        (void)hda_send_verb(dev, codec, best_pin, HDA_VERB_SET_EAPD_BTL | 0x02u, 0);

    /* Query output amp step counts for DAC and Pin. */
    uint32_t dac_amp = 0, pin_amp = 0;
    if (hda_send_verb(dev, codec, dac_nid,
                      HDA_VERB_GET_PARAM | HDA_PARAM_OUT_AMP_CAP, &dac_amp) == 0)
        dev->dac_amp_steps = (uint8_t)((dac_amp >> 8) & 0x7Fu);
    if (hda_send_verb(dev, codec, best_pin,
                      HDA_VERB_GET_PARAM | HDA_PARAM_OUT_AMP_CAP, &pin_amp) == 0)
        dev->pin_amp_steps = (uint8_t)((pin_amp >> 8) & 0x7Fu);

    dev->volume = 75u;
    (void)hda_apply_amp(dev, dac_nid, dev->dac_amp_steps, dev->volume);
    (void)hda_apply_amp(dev, best_pin, dev->pin_amp_steps, dev->volume);
    return 0;
}

static int hda_setup_output_stream(hda_dev_t *dev)
{
    const uint32_t base = dev->osd_base;

    /* Halt stream and perform Stream Reset (SRST 1 -> 0). */
    if (hda_wr16(dev, base + HDA_SD_CTL_LO, 0u) < 0)
        return -EIO;
    if (hda_wr16(dev, base + HDA_SD_CTL_LO, HDA_SD_CTL_SRST) < 0)
        return -EIO;
    for (uint32_t i = 0; i < HDA_POLL_ITERS; i++)
    {
        uint16_t ctl = 0;
        if (hda_rd16(dev, base + HDA_SD_CTL_LO, &ctl) < 0)
            return -EIO;
        if (ctl & HDA_SD_CTL_SRST)
            break;
        if (i + 1u == HDA_POLL_ITERS)
            return -ETIMEDOUT;
        cpu_relax();
    }
    if (hda_wr16(dev, base + HDA_SD_CTL_LO, 0u) < 0)
        return -EIO;
    for (uint32_t i = 0; i < HDA_POLL_ITERS; i++)
    {
        uint16_t ctl = 0;
        if (hda_rd16(dev, base + HDA_SD_CTL_LO, &ctl) < 0)
            return -EIO;
        if ((ctl & HDA_SD_CTL_SRST) == 0)
            break;
        if (i + 1u == HDA_POLL_ITERS)
            return -ETIMEDOUT;
        cpu_relax();
    }

    /* Clear sticky status bits (BCIS | FIFOE | DESE). */
    if (hda_wr8(dev, base + HDA_SD_STS, HDA_SD_STS_CLEAR) < 0)
        return -EIO;

    /* Build 4-entry BDL pointing at the 16 KiB cyclic PCM ring. */
    hda_bdl_entry_t *bdl = (hda_bdl_entry_t *)dev->bdl_dma.virt;
    for (uint32_t i = 0; i < HDA_BDL_ENTRIES; i++)
    {
        bdl[i].addr = dev->pcm_dma.phys + (uint64_t)i * HDA_BDL_CHUNK_BYTES;
        bdl[i].length = HDA_BDL_CHUNK_BYTES;
        bdl[i].ioc = 1u;
    }
    dma_barrier();

    if (hda_wr32(dev, base + HDA_SD_CBL, HDA_PCM_BUF_BYTES) < 0 ||
        hda_wr16(dev, base + HDA_SD_LVI, (uint16_t)(HDA_BDL_ENTRIES - 1u)) < 0 ||
        hda_wr16(dev, base + HDA_SD_FMT, HDA_FMT_48K_16B_2CH) < 0 ||
        hda_wr32(dev, base + HDA_SD_BDLPL,
                 (uint32_t)(dev->bdl_dma.phys & 0xFFFFFFFFu)) < 0 ||
        hda_wr32(dev, base + HDA_SD_BDLPU,
                 (uint32_t)(dev->bdl_dma.phys >> 32)) < 0 ||
        hda_wr8(dev, base + HDA_SD_CTL_HI, (uint8_t)(HDA_STREAM_TAG << 4)) < 0)
        return -EIO;

    dev->pcm_write_pos = 0;
    dev->running = 0;
    return 0;
}

static int hda_quiesce_hw(hda_dev_t *dev)
{
    if (!dev->sdk || !dev->sdk->mmio_mapped)
        return -ENODEV;

    /* 1. Stop output stream if configured. */
    if (dev->osd_base >= 0x80u)
    {
        (void)hda_wr16(dev, dev->osd_base + HDA_SD_CTL_LO, 0u);
        for (uint32_t i = 0; i < HDA_POLL_ITERS; i++)
        {
            uint16_t ctl = 0;
            if (hda_rd16(dev, dev->osd_base + HDA_SD_CTL_LO, &ctl) < 0)
                return -EIO;
            if ((ctl & HDA_SD_CTL_RUN) == 0)
                break;
            if (i + 1u == HDA_POLL_ITERS)
                return -ETIMEDOUT;
            cpu_relax();
        }
    }

    /* 2. Stop CORB and RIRB DMA engines. */
    (void)hda_wr8(dev, HDA_REG_CORBCTL, 0u);
    (void)hda_wr8(dev, HDA_REG_RIRBCTL, 0u);
    (void)hda_wr32(dev, HDA_REG_INTCTL, 0u);

    /* 3. Assert global controller reset (GCTL.CRST = 0) and confirm it holds. */
    uint32_t gctl = 0;
    if (hda_rd32(dev, HDA_REG_GCTL, &gctl) < 0)
        return -EIO;
    if (hda_wr32(dev, HDA_REG_GCTL, gctl & ~HDA_GCTL_CRST) < 0)
        return -EIO;
    if (hda_wait_gctl_crst(dev, 0u) < 0)
        return -ETIMEDOUT;

    dev->running = 0;
    return 0;
}

int hda_init(hda_dev_t *dev, mupix_drv_ctx_t *sdk)
{
    if (!dev || !sdk)
        return -EINVAL;
    memset(dev, 0, sizeof(*dev));
    dev->sdk = sdk;
    dev->dma_quiesced_ok = 1;
    dev->use_irq = (sdk->info.irq != 0) ? 1u : 0u;

    if (sdk->info.mmio_size < 0x100u)
        return -ENODEV;
    if (mupix_drv_mmio_map(sdk) < 0)
        return -EIO;

    uint16_t gcap = 0;
    if (hda_rd16(dev, HDA_REG_GCAP, &gcap) < 0)
    {
        mupix_drv_mmio_unmap(sdk);
        return -EIO;
    }

    const uint32_t iss = (uint32_t)((gcap >> 8) & 0x0Fu);
    const uint32_t oss = (uint32_t)((gcap >> 12) & 0x0Fu);
    dev->ok64 = (uint8_t)(gcap & 1u);
    if (oss == 0)
    {
        mupix_drv_mmio_unmap(sdk);
        return -ENODEV;
    }

    dev->osd_base = 0x80u + iss * 0x20u;
    if ((size_t)dev->osd_base + 0x20u > sdk->info.mmio_size)
    {
        mupix_drv_mmio_unmap(sdk);
        return -ENODEV;
    }

    int rc = hda_controller_reset(dev);
    if (rc < 0)
    {
        mupix_drv_mmio_unmap(sdk);
        return rc;
    }

    uint16_t statests = 0;
    for (uint32_t i = 0; i < 1024u; i++)
    {
        if (hda_rd16(dev, HDA_REG_STATESTS, &statests) < 0)
        {
            mupix_drv_mmio_unmap(sdk);
            return -EIO;
        }
        if (statests & 0x7FFFu)
            break;
        cpu_relax();
    }
    if ((statests & 0x7FFFu) == 0)
    {
        mupix_drv_mmio_unmap(sdk);
        return -ENODEV;
    }

    /* Allocate DMA memory for CORB/RIRB, BDL, and 16 KiB PCM ring. */
    if (mupix_drv_dma_alloc(sdk, 4096u, &dev->corb_rirb_dma) < 0 ||
        mupix_drv_dma_alloc(sdk, 4096u, &dev->bdl_dma) < 0 ||
        mupix_drv_dma_alloc(sdk, HDA_PCM_BUF_BYTES, &dev->pcm_dma) < 0)
    {
        rc = -ENOMEM;
        goto fail_dma;
    }

    memset(dev->corb_rirb_dma.virt, 0, dev->corb_rirb_dma.size);
    memset(dev->bdl_dma.virt, 0, dev->bdl_dma.size);
    memset(dev->pcm_dma.virt, 0, dev->pcm_dma.size);
    dma_barrier();

    if (!dev->ok64 &&
        ((dev->corb_rirb_dma.phys + dev->corb_rirb_dma.size > 0x100000000ULL) ||
         (dev->bdl_dma.phys + dev->bdl_dma.size > 0x100000000ULL) ||
         (dev->pcm_dma.phys + dev->pcm_dma.size > 0x100000000ULL)))
    {
        rc = -ENOMEM;
        goto fail_dma;
    }

    /* From this point onward hardware holds DMA pointers; require quiesce. */
    dev->dma_programmed = 1;
    dev->dma_quiesced_ok = 0;

    rc = hda_setup_corb_rirb(dev);
    if (rc < 0)
        goto fail_dma;

    int found_codec = 0;
    for (uint8_t c = 0; c < 15u; c++)
    {
        if ((statests & (1u << c)) == 0)
            continue;
        if (hda_probe_codec(dev, c) == 0)
        {
            found_codec = 1;
            break;
        }
    }
    if (!found_codec)
    {
        rc = -ENODEV;
        goto fail_dma;
    }

    rc = hda_setup_output_stream(dev);
    if (rc < 0)
        goto fail_dma;

    dev->initialized = 1;
    return 0;

fail_dma:
    hda_shutdown(dev);
    return rc < 0 ? rc : -EIO;
}

int hda_write_pcm(hda_dev_t *dev, const void *pcm, size_t len)
{
    if (!dev || !dev->initialized || !pcm)
        return -EINVAL;
    if (dev->faulted)
        return -EIO;
    if (len == 0)
        return 0;
    if (len > AUDIO_V2_MAX_WRITE)
        return -ERANGE;
    if ((len & 3u) != 0) /* 16-bit stereo = 4 bytes per audio frame */
        return -EINVAL;
    if (!mupix_drv_is_alive(dev->sdk))
    {
        dev->faulted = 1;
        return -ENODEV;
    }

    const uint8_t *src = (const uint8_t *)pcm;
    uint8_t *ring = (uint8_t *)dev->pcm_dma.virt;
    size_t rem = len;
    while (rem > 0)
    {
        const size_t space = (size_t)HDA_PCM_BUF_BYTES - (size_t)dev->pcm_write_pos;
        const size_t chunk = rem < space ? rem : space;
        memcpy(ring + dev->pcm_write_pos, src, chunk);
        src += chunk;
        rem -= chunk;
        dev->pcm_write_pos = (uint32_t)((dev->pcm_write_pos + chunk) % HDA_PCM_BUF_BYTES);
    }
    dma_barrier();
    dev->pcm_bytes_total += len;

    if (!dev->running)
    {
        if (hda_wr16(dev, dev->osd_base + HDA_SD_CTL_LO, HDA_SD_CTL_RUN) < 0)
        {
            dev->faulted = 1;
            return -EIO;
        }
        dev->running = 1;
    }
    return 0;
}

int hda_set_volume(hda_dev_t *dev, uint8_t vol_0_to_100)
{
    if (!dev || !dev->initialized)
        return -EINVAL;
    if (dev->faulted)
        return -EIO;
    if (vol_0_to_100 > 100u)
        vol_0_to_100 = 100u;

    int rc = hda_apply_amp(dev, dev->dac_nid, dev->dac_amp_steps, vol_0_to_100);
    if (rc < 0)
        return rc;
    rc = hda_apply_amp(dev, dev->pin_nid, dev->pin_amp_steps, vol_0_to_100);
    if (rc < 0)
        return rc;

    dev->volume = vol_0_to_100;
    return 0;
}

int hda_stop_stream(hda_dev_t *dev)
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

    if (hda_wr16(dev, dev->osd_base + HDA_SD_CTL_LO, 0u) < 0)
    {
        dev->faulted = 1;
        return -EIO;
    }
    for (uint32_t i = 0; i < HDA_POLL_ITERS; i++)
    {
        uint16_t ctl = 0;
        if (hda_rd16(dev, dev->osd_base + HDA_SD_CTL_LO, &ctl) < 0)
        {
            dev->faulted = 1;
            return -EIO;
        }
        if ((ctl & HDA_SD_CTL_RUN) == 0)
            break;
        if (i + 1u == HDA_POLL_ITERS)
        {
            dev->faulted = 1;
            return -ETIMEDOUT;
        }
        cpu_relax();
    }

    memset(dev->pcm_dma.virt, 0, dev->pcm_dma.size);
    dma_barrier();
    dev->pcm_write_pos = 0;
    dev->running = 0;
    return 0;
}

void hda_shutdown(hda_dev_t *dev)
{
    if (!dev || !dev->sdk)
        return;

    if (dev->dma_programmed)
    {
        int quiesced = 0;
        if (mupix_drv_is_alive(dev->sdk) && dev->sdk->mmio_mapped)
        {
            if (hda_quiesce_hw(dev) == 0)
                quiesced = 1;
        }
        if (quiesced)
        {
            dev->dma_quiesced_ok = 1;
            (void)mupix_drv_dma_quiesce(dev->sdk);
        }
        else
        {
            /*
             * Hardware reset failed or device was revoked while CORB/RIRB/BDL
             * DMA was live: release UNQUIESCED BEFORE freeing DMA buffers so
             * the kernel quarantines every DMA page out of PMM.
             */
            dev->dma_quiesced_ok = 0;
            mupix_drv_release_unquiesced(dev->sdk);
        }
        dev->dma_programmed = 0;
    }

    (void)mupix_drv_dma_free(dev->sdk, &dev->pcm_dma);
    (void)mupix_drv_dma_free(dev->sdk, &dev->bdl_dma);
    (void)mupix_drv_dma_free(dev->sdk, &dev->corb_rirb_dma);
    (void)mupix_drv_mmio_unmap(dev->sdk);
    dev->initialized = 0;
}
