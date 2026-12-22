// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * drivers/xhci/xhci_core.c - Portable, per-instance xHCI 1.1/1.2 host
 * controller driver built strictly on public MUPIX Driver SDK headers.
 *
 * Zero kernel headers, zero global mutable state, zero 64-bit divisions.
 */
#include "xhci_core.h"

#include <errno.h>
#include <string.h>

#ifndef XHCI_POLL_ITERS
#define XHCI_POLL_ITERS      5000000u
#endif
#ifndef XHCI_EVENT_FAST_SPINS
#define XHCI_EVENT_FAST_SPINS 64u
#endif
#ifndef XHCI_IRQ_SLICE_MS
#define XHCI_IRQ_SLICE_MS     2u
#endif
#ifndef XHCI_MAX_IRQ_WAITS
#define XHCI_MAX_IRQ_WAITS    2500u
#endif

static inline void xhci_mb_release(void)
{
    __atomic_thread_fence(__ATOMIC_RELEASE);
}

static inline void xhci_mb_acquire(void)
{
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
}

static inline void xhci_relax(void)
{
#if defined(__i386__) || defined(__x86_64__)
    __asm__ volatile("pause" ::: "memory");
#else
    __asm__ volatile("" ::: "memory");
#endif
}

static int mmio_r32(const xhci_dev_t *dev, uint32_t off, uint32_t *out)
{
    if (!dev || !dev->sdk)
        return -EINVAL;
    return mupix_drv_mmio_read32(dev->sdk, off, out);
}

static int mmio_w32(const xhci_dev_t *dev, uint32_t off, uint32_t val)
{
    if (!dev || !dev->sdk)
        return -EINVAL;
    return mupix_drv_mmio_write32(dev->sdk, off, val);
}

static int mmio_w64(const xhci_dev_t *dev, uint32_t off, uint64_t val)
{
    if (mmio_w32(dev, off, (uint32_t)(val & 0xFFFFFFFFu)) < 0)
        return -EIO;
    if (mmio_w32(dev, off + 4u, (uint32_t)(val >> 32)) < 0)
        return -EIO;
    return 0;
}

static uint32_t xhci_trb_type(uint32_t ctrl)
{
    return (ctrl >> 10) & 0x3Fu;
}

static uint32_t xhci_ev_comp(uint32_t status)
{
    return (status >> 24) & 0xFFu;
}

static uint32_t xhci_ev_residual(uint32_t status)
{
    return status & 0x00FFFFFFu;
}

static uint8_t xhci_ev_slot(uint32_t ctrl)
{
    return (uint8_t)((ctrl >> 24) & 0xFFu);
}

static uint8_t xhci_ev_ep(uint32_t ctrl)
{
    return (uint8_t)((ctrl >> 16) & 0x1Fu);
}

static int xhci_comp_to_errno(uint32_t comp)
{
    if (comp == XHCI_COMP_SUCCESS || comp == XHCI_COMP_SHORT_PACKET)
        return 0;
    if (comp == XHCI_COMP_STALL)
        return -EPIPE;
    return -EIO;
}

/* ------------------------------------------------------------------ */
/* Controller halt, reset, and BIOS/UEFI USBLEGSUP handoff             */
/* ------------------------------------------------------------------ */

static int xhci_wait_op_bits(const xhci_dev_t *dev, uint32_t reg_off,
                             uint32_t mask, uint32_t want)
{
    for (uint32_t i = 0; i < XHCI_POLL_ITERS; i++)
    {
        uint32_t v = 0;
        if (mmio_r32(dev, dev->op_base + reg_off, &v) < 0)
            return -EIO;
        if ((v & mask) == want)
            return 0;
        xhci_relax();
    }
    return -ETIMEDOUT;
}

static int xhci_halt_and_reset(const xhci_dev_t *dev)
{
    uint32_t cmd = 0;

    if (mmio_r32(dev, dev->op_base + XHCI_OP_USBCMD, &cmd) < 0)
        return -EIO;

    /* Stop controller if running (RS = 0) and confirm HCH = 1. */
    if (cmd & XHCI_CMD_RS)
    {
        cmd &= ~(XHCI_CMD_RS | XHCI_CMD_INTE | XHCI_CMD_HSEE);
        if (mmio_w32(dev, dev->op_base + XHCI_OP_USBCMD, cmd) < 0)
            return -EIO;
    }
    if (xhci_wait_op_bits(dev, XHCI_OP_USBSTS, XHCI_STS_HCH, XHCI_STS_HCH) < 0)
        return -ETIMEDOUT;

    /* Issue Host Controller Reset (HCRST = 1) and wait for HCRST=0 & CNR=0. */
    if (mmio_w32(dev, dev->op_base + XHCI_OP_USBCMD, XHCI_CMD_HCRST) < 0)
        return -EIO;
    if (xhci_wait_op_bits(dev, XHCI_OP_USBCMD, XHCI_CMD_HCRST, 0) < 0)
        return -ETIMEDOUT;
    if (xhci_wait_op_bits(dev, XHCI_OP_USBSTS, XHCI_STS_CNR, 0) < 0)
        return -ETIMEDOUT;

    return 0;
}

static void xhci_bios_handoff(xhci_dev_t *dev, uint32_t xecp_off)
{
    uint32_t off = xecp_off;

    for (uint32_t guard = 0; guard < 64u && off != 0; guard++)
    {
        if (off + 8u > dev->sdk->info.mmio_size)
            break;

        uint32_t dw0 = 0;
        if (mmio_r32(dev, off, &dw0) < 0)
            break;

        const uint8_t cap_id = (uint8_t)(dw0 & 0xFFu);
        const uint8_t next = (uint8_t)((dw0 >> 8) & 0xFFu);

        if (cap_id == XHCI_XECP_LEGSUP)
        {
            if (dw0 & XHCI_LEGSUP_BIOS)
            {
                (void)mmio_w32(dev, off, dw0 | XHCI_LEGSUP_OS);
                for (uint32_t i = 0; i < XHCI_POLL_ITERS; i++)
                {
                    uint32_t cur = 0;
                    if (mmio_r32(dev, off, &cur) < 0)
                        break;
                    if (!(cur & XHCI_LEGSUP_BIOS))
                    {
                        dev->legsup_handoff_done = 1;
                        break;
                    }
                    xhci_relax();
                }
            }
            /* Disable BIOS SMI generation and clear RW1C SMI status bits. */
            uint32_t ctl = 0;
            if (mmio_r32(dev, off + 4u, &ctl) == 0)
                (void)mmio_w32(dev, off + 4u, ctl & 0xE00E0000u);
            break;
        }

        if (next == 0)
            break;
        const uint32_t step = (uint32_t)next << 2;
        if (step > dev->sdk->info.mmio_size - off)
            break;
        off += step;
    }
}

static void xhci_abort_faulted(xhci_dev_t *dev)
{
    if (!dev)
        return;
    dev->faulted = 1;
    dev->initialized = 0;
    if (dev->sdk && dev->sdk->mmio_mapped)
        (void)xhci_halt_and_reset(dev);
}

/* ------------------------------------------------------------------ */
/* TRB Producer Ring & Event Ring Consumer                             */
/* ------------------------------------------------------------------ */

static int xhci_ring_alloc(xhci_dev_t *dev, xhci_ring_t *r)
{
    memset(r, 0, sizeof(*r));
    r->dma.fd = -1;

    if (mupix_drv_dma_alloc(dev->sdk, XHCI_PAGE_SIZE, &r->dma) < 0)
        return -ENOMEM;

    memset(r->dma.virt, 0, XHCI_PAGE_SIZE);
    r->trbs = (xhci_trb_t *)r->dma.virt;
    r->phys = r->dma.phys;
    r->enqueue = 0;
    r->cycle = 1u;
    r->active = 1u;

    /* Install permanent Link TRB at the last entry pointing back to base. */
    xhci_trb_t *link = &r->trbs[XHCI_RING_TRBS - 1u];
    link->param = r->phys;
    link->status = 0;
    link->control = (XHCI_TRB_LINK << 10) | XHCI_TRB_TC;
    return 0;
}

static void xhci_ring_free(xhci_dev_t *dev, xhci_ring_t *r)
{
    if (!dev || !dev->sdk || !r)
        return;
    if (r->dma.fd >= 0)
        (void)mupix_drv_dma_free(dev->sdk, &r->dma);
    r->trbs = NULL;
    r->phys = 0;
    r->active = 0;
}

static uint64_t xhci_ring_push(xhci_ring_t *r, uint64_t param, uint32_t status,
                               uint32_t control)
{
    const uint16_t idx = r->enqueue;
    const uint64_t trb_pa = r->phys + ((uint64_t)idx << 4);
    xhci_trb_t *t = &r->trbs[idx];

    t->param = param;
    t->status = status;
    xhci_mb_release();
    t->control = (control & ~XHCI_TRB_CYCLE) | (r->cycle & 1u);

    r->enqueue++;
    if (r->enqueue >= XHCI_RING_TRBS - 1u)
    {
        xhci_trb_t *link = &r->trbs[XHCI_RING_TRBS - 1u];
        link->param = r->phys;
        link->status = 0;
        xhci_mb_release();
        link->control = (XHCI_TRB_LINK << 10) | XHCI_TRB_TC | (r->cycle & 1u);
        r->enqueue = 0;
        r->cycle ^= 1u;
    }

    return trb_pa;
}

static int xhci_ring_doorbell(xhci_dev_t *dev, uint8_t slot_id, uint32_t target)
{
    xhci_mb_release();
    return mmio_w32(dev, dev->db_base + ((uint32_t)slot_id << 2), target);
}

static int xhci_ack_event(xhci_dev_t *dev)
{
    const uint64_t erdp = dev->ev_ring_dma.phys + ((uint64_t)dev->ev_dequeue << 4);
    const uint32_t ir0 = dev->rt_base + XHCI_IR0_OFF;

    if (mmio_w64(dev, ir0 + XHCI_IR_ERDP, erdp | XHCI_ERDP_EHB) < 0)
        return -EIO;
    /* Clear pending interrupt flags (RW1C). */
    (void)mmio_w32(dev, dev->op_base + XHCI_OP_USBSTS, XHCI_STS_EINT);
    (void)mmio_w32(dev, ir0 + XHCI_IR_IMAN,
                   XHCI_IMAN_IP | (dev->use_irq ? XHCI_IMAN_IE : 0u));
    return 0;
}

static int xhci_check_fatal_sts(xhci_dev_t *dev)
{
    uint32_t sts = 0;
    if (mmio_r32(dev, dev->op_base + XHCI_OP_USBSTS, &sts) < 0)
        return -EIO;
    if (sts & (XHCI_STS_HSE | XHCI_STS_HCE))
        return -EIO;
    return 0;
}

/*
 * Wait for the next Event TRB matching @want_type (draining unrelated async
 * events such as Port Status Change Events cleanly along the way).
 * When @poll_limit > 0 (soft poll for Interrupt IN), returns -EAGAIN on
 * timeout WITHOUT faulting the controller so the caller can safely stop the
 * endpoint and advance its TR Dequeue Pointer.
 */
static int xhci_wait_event_ex(xhci_dev_t *dev, uint32_t want_type,
                              uint8_t match_slot, uint8_t match_ep,
                              uint32_t poll_limit, xhci_trb_t *ev_out)
{
    if (!dev || !dev->ev_ring || dev->faulted)
        return -EIO;

    const int soft_poll = (poll_limit > 0);
    const uint32_t max_iters = soft_poll ? poll_limit : XHCI_POLL_ITERS;

    for (uint32_t events_seen = 0; events_seen < XHCI_RING_TRBS; events_seen++)
    {
        volatile xhci_trb_t *e = &dev->ev_ring[dev->ev_dequeue];
        int ready = 0;
        uint32_t ctrl = 0;

        const uint32_t fast = max_iters < XHCI_EVENT_FAST_SPINS
                                  ? max_iters
                                  : XHCI_EVENT_FAST_SPINS;
        for (uint32_t s = 0; s < fast; s++)
        {
            ctrl = __atomic_load_n(&e->control, __ATOMIC_ACQUIRE);
            if ((ctrl & XHCI_TRB_CYCLE) == dev->ev_cycle)
            {
                ready = 1;
                break;
            }
            xhci_relax();
        }

        if (!ready && !soft_poll && dev->use_irq && dev->sdk->info.irq != 0)
        {
            for (uint32_t w = 0; w < XHCI_MAX_IRQ_WAITS; w++)
            {
                ctrl = __atomic_load_n(&e->control, __ATOMIC_ACQUIRE);
                if ((ctrl & XHCI_TRB_CYCLE) == dev->ev_cycle)
                {
                    ready = 1;
                    break;
                }
                if (xhci_check_fatal_sts(dev) < 0)
                {
                    dev->errors++;
                    xhci_abort_faulted(dev);
                    return -EIO;
                }
                uint32_t cnt = 0;
                const int wrc = mupix_drv_irq_wait(dev->sdk, XHCI_IRQ_SLICE_MS, &cnt);
                if (wrc == 0)
                {
                    (void)mupix_drv_irq_ack(dev->sdk);
                }
                else if (wrc < 0 && errno == ENODEV)
                {
                    dev->use_irq = 0;
                    break;
                }
            }
        }

        if (!ready)
        {
            for (uint32_t i = 0; i < max_iters; i++)
            {
                ctrl = __atomic_load_n(&e->control, __ATOMIC_ACQUIRE);
                if ((ctrl & XHCI_TRB_CYCLE) == dev->ev_cycle)
                {
                    ready = 1;
                    break;
                }
                if ((i & 0xFFu) == 0xFFu && xhci_check_fatal_sts(dev) < 0)
                {
                    dev->errors++;
                    xhci_abort_faulted(dev);
                    return -EIO;
                }
                xhci_relax();
            }
        }

        if (!ready)
        {
            if (soft_poll)
                return -EAGAIN;
            dev->errors++;
            xhci_abort_faulted(dev);
            return -ETIMEDOUT;
        }

        xhci_mb_acquire();
        xhci_trb_t ev;
        ev.param = e->param;
        ev.status = e->status;
        ev.control = ctrl;

        dev->ev_dequeue++;
        if (dev->ev_dequeue >= XHCI_RING_TRBS)
        {
            dev->ev_dequeue = 0;
            dev->ev_cycle ^= 1u;
        }

        if (xhci_ack_event(dev) < 0)
        {
            dev->errors++;
            xhci_abort_faulted(dev);
            return -EIO;
        }

        const uint32_t type = xhci_trb_type(ev.control);
        if (type == XHCI_TRB_PORT_STATUS_CHG)
        {
            dev->port_change_pending = 1;
            continue;
        }

        if (type == want_type)
        {
            if (want_type == XHCI_TRB_TRANSFER_EVENT)
            {
                if (xhci_ev_slot(ev.control) != match_slot ||
                    xhci_ev_ep(ev.control) != match_ep)
                    continue;
            }
            if (ev_out)
                *ev_out = ev;
            return 0;
        }
    }

    dev->errors++;
    xhci_abort_faulted(dev);
    return -EIO;
}

static int xhci_wait_event(xhci_dev_t *dev, uint32_t want_type,
                           uint8_t match_slot, uint8_t match_ep,
                           xhci_trb_t *ev_out)
{
    return xhci_wait_event_ex(dev, want_type, match_slot, match_ep, 0, ev_out);
}

static int xhci_submit_cmd(xhci_dev_t *dev, uint64_t param, uint32_t status,
                           uint32_t control, xhci_trb_t *ev_out)
{
    if (dev->faulted)
        return -EIO;

    if (dev->use_irq && dev->sdk->info.irq != 0)
        (void)mupix_drv_irq_ack(dev->sdk);

    const uint64_t cmd_pa = xhci_ring_push(&dev->cmd_ring, param, status, control);
    if (xhci_ring_doorbell(dev, 0, 0) < 0)
    {
        dev->errors++;
        xhci_abort_faulted(dev);
        return -EIO;
    }

    xhci_trb_t ev;
    const int rc = xhci_wait_event(dev, XHCI_TRB_CMD_COMPLETION, 0, 0, &ev);
    if (rc < 0)
        return rc;

    if (ev.param != 0 && ev.param != cmd_pa)
    {
        dev->errors++;
        xhci_abort_faulted(dev);
        return -EIO;
    }

    const uint32_t comp = xhci_ev_comp(ev.status);
    if (ev_out)
        *ev_out = ev;
    if (comp != XHCI_COMP_SUCCESS)
    {
        dev->errors++;
        return xhci_comp_to_errno(comp);
    }

    dev->cmds_ok++;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Context Construction Helpers (32B and 64B CSZ compatible)           */
/* ------------------------------------------------------------------ */

static uint32_t *xhci_in_ctx_ptr(xhci_dev_t *dev, uint32_t index)
{
    return (uint32_t *)((uint8_t *)dev->in_ctx_dma.virt +
                        (size_t)index * dev->ctx_size);
}

static uint16_t xhci_default_ep0_mps(uint8_t speed)
{
    switch (speed)
    {
    case USB_SPEED_LOW:    return 8u;
    case USB_SPEED_FULL:   return 8u; /* Updated via Evaluate Context after first 8B desc */
    case USB_SPEED_HIGH:   return 64u;
    case USB_SPEED_SUPER:
    case USB_SPEED_SUPERP: return 512u;
    default:               return 8u;
    }
}

static uint8_t xhci_ep_type_code(uint8_t ep_addr, uint8_t ep_attr)
{
    const int is_in = (ep_addr & 0x80u) != 0;
    switch (ep_attr & 0x03u)
    {
    case USB_EP_TYPE_ISOCH: return is_in ? XHCI_EP_ISOCH_IN : XHCI_EP_ISOCH_OUT;
    case USB_EP_TYPE_BULK:  return is_in ? XHCI_EP_BULK_IN  : XHCI_EP_BULK_OUT;
    case USB_EP_TYPE_INTR:  return is_in ? XHCI_EP_INTR_IN  : XHCI_EP_INTR_OUT;
    default:                return XHCI_EP_CONTROL;
    }
}

/* Convert USB bInterval to xHCI Endpoint Context Interval (125us * 2^val). */
static uint8_t xhci_encode_interval(uint8_t speed, uint8_t ep_attr,
                                    uint8_t b_interval)
{
    const uint8_t t = ep_attr & 0x03u;
    if (t == USB_EP_TYPE_BULK || t == USB_EP_TYPE_CONTROL)
        return 0;

    if (speed == USB_SPEED_HIGH || speed == USB_SPEED_SUPER ||
        speed == USB_SPEED_SUPERP)
    {
        if (b_interval == 0)
            return 0;
        return (uint8_t)(b_interval > 16u ? 15u : (b_interval - 1u));
    }

    /* FS / LS interrupt: bInterval is in ms (1..255); convert ms -> 125us frames. */
    uint32_t frames = (uint32_t)(b_interval == 0 ? 1u : b_interval) * 8u;
    uint8_t exp = 0;
    while ((1u << (exp + 1u)) <= frames && exp < 10u)
        exp++;
    if (exp < 3u)
        exp = 3u;
    return exp;
}

static void xhci_free_slot_resources(xhci_dev_t *dev, xhci_slot_t *s)
{
    if (!dev || !s)
        return;

    for (uint32_t dci = 1u; dci < XHCI_MAX_DCI; dci++)
        xhci_ring_free(dev, &s->ep_rings[dci]);

    if (s->dev_ctx_dma.fd >= 0)
        (void)mupix_drv_dma_free(dev->sdk, &s->dev_ctx_dma);

    if (dev->dcbaa_dma.virt && s->slot_id >= 1u && s->slot_id <= XHCI_MAX_SLOTS)
    {
        uint64_t *dcbaa = (uint64_t *)dev->dcbaa_dma.virt;
        dcbaa[s->slot_id] = 0;
        xhci_mb_release();
    }

    memset(s, 0, sizeof(*s));
    s->dev_ctx_dma.fd = -1;
    for (uint32_t dci = 0; dci < XHCI_MAX_DCI; dci++)
        s->ep_rings[dci].dma.fd = -1;
}

/* ------------------------------------------------------------------ */
/* Control, Bulk, Interrupt Transfers & Endpoint Recovery              */
/* ------------------------------------------------------------------ */

int xhci_control_xfer(xhci_dev_t *dev, uint8_t slot_id,
                      const usb_setup_packet_t *setup,
                      void *data, uint32_t len)
{
    if (!dev || !dev->initialized || dev->faulted)
        return -EIO;
    if (!setup || slot_id == 0 || slot_id > XHCI_MAX_SLOTS)
        return -EINVAL;
    if (len > XHCI_BOUNCE_BYTES || (len > 0 && !data))
        return -ERANGE;

    xhci_slot_t *s = &dev->slots[slot_id];
    if (!s->in_use || !s->ep_rings[1].active)
        return -ENODEV;

    const int is_in = (setup->bmRequestType & USB_REQ_DIR_IN) != 0;
    if (len > 0 && !is_in)
    {
        memcpy(dev->bounce_dma.virt, data, len);
        xhci_mb_release();
    }

    xhci_ring_t *ep0 = &s->ep_rings[1];
    uint32_t trt = XHCI_TRB_TRT_NONE;
    if (len > 0)
        trt = is_in ? XHCI_TRB_TRT_IN : XHCI_TRB_TRT_OUT;

    /* 1. Setup Stage TRB (8-byte setup packet in param, IDT=1, transfer len=8). */
    const uint64_t setup_word = usb_setup_to_u64(setup);
    (void)xhci_ring_push(ep0, setup_word, 8u,
                         (XHCI_TRB_SETUP << 10) | XHCI_TRB_IDT | trt);

    /* 2. Optional Data Stage TRB. */
    if (len > 0)
    {
        const uint32_t dctrl = (XHCI_TRB_DATA << 10) |
                               (is_in ? XHCI_TRB_DIR_IN : 0u);
        (void)xhci_ring_push(ep0, dev->bounce_dma.phys, len, dctrl);
    }

    /* 3. Status Stage TRB (direction opposite Data Stage, or IN if no Data Stage). */
    const uint32_t sdir = (len > 0 && is_in) ? 0u : XHCI_TRB_DIR_IN;
    (void)xhci_ring_push(ep0, 0, 0,
                         (XHCI_TRB_STATUS << 10) | XHCI_TRB_IOC | sdir);

    if (dev->use_irq && dev->sdk->info.irq != 0)
        (void)mupix_drv_irq_ack(dev->sdk);

    if (xhci_ring_doorbell(dev, slot_id, 1u) < 0)
    {
        dev->errors++;
        xhci_abort_faulted(dev);
        return -EIO;
    }

    xhci_trb_t ev;
    const int rc = xhci_wait_event(dev, XHCI_TRB_TRANSFER_EVENT, slot_id, 1u, &ev);
    if (rc < 0)
        return rc;

    const uint32_t comp = xhci_ev_comp(ev.status);
    const int err = xhci_comp_to_errno(comp);
    if (err < 0)
    {
        dev->errors++;
        return err;
    }

    uint32_t residual = xhci_ev_residual(ev.status);
    if (residual > len)
        residual = len;
    const uint32_t xferred = len - residual;

    if (xferred > 0 && is_in)
    {
        xhci_mb_acquire();
        memcpy(data, dev->bounce_dma.virt, xferred);
    }

    dev->xfers_ok++;
    return (int)xferred;
}

int xhci_ep_xfer_poll(xhci_dev_t *dev, uint8_t slot_id, uint8_t ep_addr,
                      void *data, uint32_t len, uint32_t poll_iters)
{
    if (!dev || !dev->initialized || dev->faulted)
        return -EIO;
    if (slot_id == 0 || slot_id > XHCI_MAX_SLOTS || (ep_addr & 0x0Fu) == 0)
        return -EINVAL;
    if (len > XHCI_BOUNCE_BYTES || (len > 0 && !data))
        return -ERANGE;

    const uint8_t dci = usb_ep_to_dci(ep_addr);
    if (dci < 2u || dci >= XHCI_MAX_DCI)
        return -EINVAL;

    xhci_slot_t *s = &dev->slots[slot_id];
    if (!s->in_use || !s->ep_rings[dci].active)
        return -ENODEV;

    const int is_in = (ep_addr & 0x80u) != 0;
    if (len > 0 && !is_in)
    {
        memcpy(dev->bounce_dma.virt, data, len);
        xhci_mb_release();
    }

    const uint32_t ctrl = (XHCI_TRB_NORMAL << 10) | XHCI_TRB_IOC |
                          (is_in ? XHCI_TRB_ISP : 0u);
    (void)xhci_ring_push(&s->ep_rings[dci], len > 0 ? dev->bounce_dma.phys : 0,
                         len, ctrl);

    if (dev->use_irq && dev->sdk->info.irq != 0)
        (void)mupix_drv_irq_ack(dev->sdk);

    if (xhci_ring_doorbell(dev, slot_id, dci) < 0)
    {
        dev->errors++;
        xhci_abort_faulted(dev);
        return -EIO;
    }

    xhci_trb_t ev;
    const int rc = xhci_wait_event_ex(dev, XHCI_TRB_TRANSFER_EVENT, slot_id,
                                      dci, poll_iters, &ev);
    if (rc == -EAGAIN && poll_iters > 0)
    {
        /*
         * Idle Interrupt IN poll: safely stop endpoint and advance TR Dequeue
         * Pointer past the unconsumed TRB so bounce_dma is never touched by
         * hardware after returning -EAGAIN.
         */
        const uint32_t stop_ctrl = (XHCI_TRB_STOP_ENDPOINT << 10) |
                                   ((uint32_t)dci << 16) |
                                   ((uint32_t)slot_id << 24);
        if (xhci_submit_cmd(dev, 0, 0, stop_ctrl, NULL) < 0)
            return -EIO;

        xhci_ring_t *r = &s->ep_rings[dci];
        const uint64_t deq_ptr = (r->phys + ((uint64_t)r->enqueue << 4)) |
                                 (uint64_t)(r->cycle & 1u);
        const uint32_t deq_ctrl = (XHCI_TRB_SET_TR_DEQUEUE << 10) |
                                  ((uint32_t)dci << 16) |
                                  ((uint32_t)slot_id << 24);
        if (xhci_submit_cmd(dev, deq_ptr, 0, deq_ctrl, NULL) < 0)
            return -EIO;
        return -EAGAIN;
    }
    if (rc < 0)
        return rc;

    const uint32_t comp = xhci_ev_comp(ev.status);
    const int err = xhci_comp_to_errno(comp);
    if (err < 0)
    {
        dev->errors++;
        return err;
    }

    uint32_t residual = xhci_ev_residual(ev.status);
    if (residual > len)
        residual = len;
    const uint32_t xferred = len - residual;

    if (xferred > 0 && is_in)
    {
        xhci_mb_acquire();
        memcpy(data, dev->bounce_dma.virt, xferred);
    }

    dev->xfers_ok++;
    return (int)xferred;
}

int xhci_ep_xfer(xhci_dev_t *dev, uint8_t slot_id, uint8_t ep_addr,
                 void *data, uint32_t len)
{
    return xhci_ep_xfer_poll(dev, slot_id, ep_addr, data, len, 0);
}

int xhci_reset_endpoint(xhci_dev_t *dev, uint8_t slot_id, uint8_t ep_addr)
{
    if (!dev || !dev->initialized || dev->faulted)
        return -EIO;
    if (slot_id == 0 || slot_id > XHCI_MAX_SLOTS)
        return -EINVAL;

    const uint8_t dci = usb_ep_to_dci(ep_addr);
    if (dci < 1u || dci >= XHCI_MAX_DCI)
        return -EINVAL;

    xhci_slot_t *s = &dev->slots[slot_id];
    if (!s->in_use || !s->ep_rings[dci].active)
        return -ENODEV;

    /* 1. Reset Endpoint Command (moves Halted -> Stopped). */
    const uint32_t reset_ctrl = (XHCI_TRB_RESET_ENDPOINT << 10) |
                                ((uint32_t)dci << 16) |
                                ((uint32_t)slot_id << 24);
    int rc = xhci_submit_cmd(dev, 0, 0, reset_ctrl, NULL);
    if (rc < 0)
        return rc;

    /* 2. Set TR Dequeue Pointer to current enqueue + cycle state. */
    xhci_ring_t *r = &s->ep_rings[dci];
    const uint64_t deq_ptr = (r->phys + ((uint64_t)r->enqueue << 4)) |
                             (uint64_t)(r->cycle & 1u);
    const uint32_t deq_ctrl = (XHCI_TRB_SET_TR_DEQUEUE << 10) |
                              ((uint32_t)dci << 16) |
                              ((uint32_t)slot_id << 24);
    return xhci_submit_cmd(dev, deq_ptr, 0, deq_ctrl, NULL);
}

/* ------------------------------------------------------------------ */
/* Root-Hub Port Reset & USB Device Enumeration                        */
/* ------------------------------------------------------------------ */

static int xhci_port_reset(xhci_dev_t *dev, uint32_t port, uint8_t *speed_out)
{
    const uint32_t reg = dev->op_base + XHCI_OP_PORTSC_BASE +
                         (port - 1u) * XHCI_OP_PORT_STRIDE;
    uint32_t sc = 0;

    if (mmio_r32(dev, reg, &sc) < 0)
        return -EIO;
    if (!(sc & XHCI_PORTSC_CCS))
        return -ENODEV;

    /* Clear stale RW1C change bits without touching PED. */
    if (sc & XHCI_PORTSC_CHANGE_MASK)
    {
        (void)mmio_w32(dev, reg, (sc & XHCI_PORTSC_PRESERVE) |
                                 (sc & XHCI_PORTSC_CHANGE_MASK));
        if (mmio_r32(dev, reg, &sc) < 0)
            return -EIO;
    }

    uint8_t speed = (uint8_t)((sc >> 10) & 0xFu);

    /* USB 3.0+ ports auto-enable; USB 2.0 ports require a Port Reset (PR). */
    if (!(sc & XHCI_PORTSC_PED))
    {
        if (mmio_w32(dev, reg, (sc & XHCI_PORTSC_PRESERVE) | XHCI_PORTSC_PR) < 0)
            return -EIO;

        int reset_done = 0;
        for (uint32_t i = 0; i < XHCI_POLL_ITERS; i++)
        {
            if (mmio_r32(dev, reg, &sc) < 0)
                return -EIO;
            if ((sc & XHCI_PORTSC_PRC) || ((sc & XHCI_PORTSC_PED) && !(sc & XHCI_PORTSC_PR)))
            {
                reset_done = 1;
                break;
            }
            xhci_relax();
        }
        if (!reset_done || !(sc & XHCI_PORTSC_PED))
            return -EIO;

        /* Acknowledge PRC/CSC change bits. */
        (void)mmio_w32(dev, reg, (sc & XHCI_PORTSC_PRESERVE) |
                                 (sc & XHCI_PORTSC_CHANGE_MASK));
        speed = (uint8_t)((sc >> 10) & 0xFu);
    }

    if (speed == USB_SPEED_UNKNOWN)
        speed = USB_SPEED_FULL;
    if (speed_out)
        *speed_out = speed;
    return 0;
}

static int xhci_read_string_desc(xhci_dev_t *dev, uint8_t slot_id,
                                 uint8_t str_idx, char *out, size_t out_cap)
{
    if (!out || out_cap == 0)
        return 0;
    out[0] = '\0';
    if (str_idx == 0)
        return 0;

    uint8_t buf[128];
    memset(buf, 0, sizeof(buf));
    usb_setup_packet_t setup;
    setup.bmRequestType = USB_REQ_DIR_IN | USB_REQ_TYPE_STANDARD | USB_REQ_RECIP_DEVICE;
    setup.bRequest      = USB_REQ_GET_DESCRIPTOR;
    setup.wValue        = (uint16_t)(((uint16_t)USB_DESC_STRING << 8) | str_idx);
    setup.wIndex        = 0x0409u; /* English (US) */
    setup.wLength       = sizeof(buf);

    const int n = xhci_control_xfer(dev, slot_id, &setup, buf, sizeof(buf));
    if (n < 2)
        return -1;
    usb_utf16le_to_ascii(buf, (size_t)n, out, out_cap);
    return 0;
}

static int xhci_configure_endpoints(xhci_dev_t *dev, xhci_slot_t *s)
{
    if (s->info.num_endpoints == 0)
        return 0;

    memset(dev->in_ctx_dma.virt, 0, XHCI_PAGE_SIZE);
    uint32_t *icc = xhci_in_ctx_ptr(dev, 0);
    uint32_t *slot_ctx = xhci_in_ctx_ptr(dev, 1);

    uint32_t add_flags = (1u << 0); /* Slot Context always added */
    uint8_t max_dci = 1u;

    for (uint8_t i = 0; i < s->info.num_endpoints; i++)
    {
        const mupix_usb_ep_info_t *ep = &s->info.endpoints[i];
        const uint8_t dci = ep->dci;
        if (dci < 2u || dci >= XHCI_MAX_DCI)
            continue;

        if (!s->ep_rings[dci].active)
        {
            if (xhci_ring_alloc(dev, &s->ep_rings[dci]) < 0)
                return -ENOMEM;
        }

        add_flags |= (1u << dci);
        if (dci > max_dci)
            max_dci = dci;

        uint32_t *ep_ctx = xhci_in_ctx_ptr(dev, 1u + dci);
        const uint8_t ep_type = xhci_ep_type_code(ep->addr, ep->attr);
        const uint8_t interval = xhci_encode_interval(s->speed, ep->attr,
                                                      ep->interval);
        const uint32_t avg_trb = ((ep->attr & 0x03u) == USB_EP_TYPE_BULK)
                                     ? 1024u
                                     : (uint32_t)ep->max_packet;
        const uint32_t esit = ((ep->attr & 0x03u) == USB_EP_TYPE_INTR ||
                               (ep->attr & 0x03u) == USB_EP_TYPE_ISOCH)
                                  ? (uint32_t)ep->max_packet
                                  : 0u;

        ep_ctx[0] = ((uint32_t)interval << 16);
        ep_ctx[1] = ((uint32_t)ep->max_packet << 16) |
                    ((uint32_t)ep_type << 3) |
                    (3u << 1); /* CErr = 3 */
        const uint64_t tr_ptr = s->ep_rings[dci].phys | 1ULL;
        ep_ctx[2] = (uint32_t)(tr_ptr & 0xFFFFFFFFu);
        ep_ctx[3] = (uint32_t)(tr_ptr >> 32);
        ep_ctx[4] = (avg_trb & 0xFFFFu) | ((esit & 0xFFFFu) << 16);
    }

    icc[0] = 0;
    icc[1] = add_flags;
    slot_ctx[0] = ((uint32_t)max_dci << 27) | ((uint32_t)s->speed << 20);
    slot_ctx[1] = ((uint32_t)s->port << 16);

    xhci_mb_release();
    const uint32_t ctrl = (XHCI_TRB_CONFIG_ENDPOINT << 10) |
                          ((uint32_t)s->slot_id << 24);
    return xhci_submit_cmd(dev, dev->in_ctx_dma.phys, 0, ctrl, NULL);
}

static int xhci_enumerate_port(xhci_dev_t *dev, uint32_t port)
{
    uint8_t speed = 0;
    int rc = xhci_port_reset(dev, port, &speed);
    if (rc < 0)
        return rc;

    /* 1. Enable Slot Command. */
    xhci_trb_t ev;
    rc = xhci_submit_cmd(dev, 0, 0, (XHCI_TRB_ENABLE_SLOT << 10), &ev);
    if (rc < 0)
        return rc;

    const uint8_t slot_id = xhci_ev_slot(ev.control);
    if (slot_id == 0 || slot_id > XHCI_MAX_SLOTS || dev->slots[slot_id].in_use)
        return -EIO;

    xhci_slot_t *s = &dev->slots[slot_id];
    memset(s, 0, sizeof(*s));
    s->dev_ctx_dma.fd = -1;
    for (uint32_t dci = 0; dci < XHCI_MAX_DCI; dci++)
        s->ep_rings[dci].dma.fd = -1;

    s->slot_id = slot_id;
    s->port = (uint8_t)port;
    s->speed = speed;

    if (mupix_drv_dma_alloc(dev->sdk, XHCI_PAGE_SIZE, &s->dev_ctx_dma) < 0 ||
        xhci_ring_alloc(dev, &s->ep_rings[1]) < 0)
    {
        xhci_free_slot_resources(dev, s);
        (void)xhci_submit_cmd(dev, 0, 0,
                              (XHCI_TRB_DISABLE_SLOT << 10) |
                              ((uint32_t)slot_id << 24), NULL);
        return -ENOMEM;
    }
    memset(s->dev_ctx_dma.virt, 0, XHCI_PAGE_SIZE);

    uint64_t *dcbaa = (uint64_t *)dev->dcbaa_dma.virt;
    dcbaa[slot_id] = s->dev_ctx_dma.phys;
    xhci_mb_release();

    /* 2. Address Device Command (Input Context: Slot + EP0). */
    const uint16_t init_mps = xhci_default_ep0_mps(speed);
    memset(dev->in_ctx_dma.virt, 0, XHCI_PAGE_SIZE);
    uint32_t *icc = xhci_in_ctx_ptr(dev, 0);
    uint32_t *slot_ctx = xhci_in_ctx_ptr(dev, 1);
    uint32_t *ep0_ctx = xhci_in_ctx_ptr(dev, 2);

    icc[0] = 0;
    icc[1] = (1u << 0) | (1u << 1); /* A0 (Slot) + A1 (EP0) */
    slot_ctx[0] = (1u << 27) | ((uint32_t)speed << 20); /* Context Entries = 1 */
    slot_ctx[1] = (port << 16);
    ep0_ctx[1] = ((uint32_t)init_mps << 16) | (XHCI_EP_CONTROL << 3) | (3u << 1);
    const uint64_t ep0_tr = s->ep_rings[1].phys | 1ULL;
    ep0_ctx[2] = (uint32_t)(ep0_tr & 0xFFFFFFFFu);
    ep0_ctx[3] = (uint32_t)(ep0_tr >> 32);
    ep0_ctx[4] = 8u; /* Average TRB Length */
    xhci_mb_release();

    rc = xhci_submit_cmd(dev, dev->in_ctx_dma.phys, 0,
                         (XHCI_TRB_ADDRESS_DEVICE << 10) |
                         ((uint32_t)slot_id << 24), NULL);
    if (rc < 0)
        goto fail_slot;

    s->in_use = 1u;

    /* 3. Read Device Descriptor (first 8 bytes for FS MPS discovery, then full 18B). */
    usb_device_desc_t ddesc;
    memset(&ddesc, 0, sizeof(ddesc));
    usb_setup_packet_t setup;
    setup.bmRequestType = USB_REQ_DIR_IN | USB_REQ_TYPE_STANDARD | USB_REQ_RECIP_DEVICE;
    setup.bRequest      = USB_REQ_GET_DESCRIPTOR;
    setup.wValue        = (uint16_t)(USB_DESC_DEVICE << 8);
    setup.wIndex        = 0;
    setup.wLength       = (speed == USB_SPEED_FULL) ? 8u : (uint16_t)sizeof(ddesc);

    int got = xhci_control_xfer(dev, slot_id, &setup, &ddesc, setup.wLength);
    if (got < 8)
    {
        rc = got < 0 ? got : -EIO;
        goto fail_slot;
    }

    if (speed == USB_SPEED_FULL)
    {
        const uint16_t real_mps = ddesc.bMaxPacketSize0 ? ddesc.bMaxPacketSize0 : 8u;
        if (real_mps != init_mps)
        {
            memset(dev->in_ctx_dma.virt, 0, XHCI_PAGE_SIZE);
            icc = xhci_in_ctx_ptr(dev, 0);
            ep0_ctx = xhci_in_ctx_ptr(dev, 2);
            icc[1] = (1u << 1); /* Evaluate EP0 only */
            ep0_ctx[1] = ((uint32_t)real_mps << 16) | (XHCI_EP_CONTROL << 3) | (3u << 1);
            xhci_mb_release();
            (void)xhci_submit_cmd(dev, dev->in_ctx_dma.phys, 0,
                                  (XHCI_TRB_EVAL_CONTEXT << 10) |
                                  ((uint32_t)slot_id << 24), NULL);
        }
        setup.wLength = sizeof(ddesc);
        got = xhci_control_xfer(dev, slot_id, &setup, &ddesc, sizeof(ddesc));
        if (got < (int)sizeof(ddesc))
        {
            rc = got < 0 ? got : -EIO;
            goto fail_slot;
        }
    }

    s->info.slot_id      = slot_id;
    s->info.port         = port;
    s->info.speed        = speed;
    s->info.vendor_id    = ddesc.idVendor;
    s->info.product_id   = ddesc.idProduct;
    s->info.bcd_device   = ddesc.bcdDevice;
    s->info.dev_class    = ddesc.bDeviceClass;
    s->info.dev_subclass = ddesc.bDeviceSubClass;
    s->info.dev_protocol = ddesc.bDeviceProtocol;
    s->info.max_packet0  = ddesc.bMaxPacketSize0;
    if (ddesc.bDeviceClass == USB_CLASS_HUB)
        s->info.flags |= USB_DEV_FLAG_HUB;

    /* 4. Read Configuration Descriptor header + full payload. */
    uint8_t cfg_buf[1024];
    memset(cfg_buf, 0, sizeof(cfg_buf));
    setup.wValue  = (uint16_t)(USB_DESC_CONFIG << 8);
    setup.wIndex  = 0;
    setup.wLength = sizeof(usb_config_desc_t);

    got = xhci_control_xfer(dev, slot_id, &setup, cfg_buf, setup.wLength);
    if (got >= (int)sizeof(usb_config_desc_t))
    {
        uint16_t total = (uint16_t)cfg_buf[2] | ((uint16_t)cfg_buf[3] << 8);
        if (total < sizeof(usb_config_desc_t))
            total = sizeof(usb_config_desc_t);
        if (total > sizeof(cfg_buf))
            total = sizeof(cfg_buf);

        setup.wLength = total;
        got = xhci_control_xfer(dev, slot_id, &setup, cfg_buf, total);
        if (got >= (int)sizeof(usb_config_desc_t))
            (void)usb_parse_config_desc(cfg_buf, (size_t)got, &s->info);
    }

    /* 5. Best-effort Manufacturer & Product strings. */
    (void)xhci_read_string_desc(dev, slot_id, ddesc.iManufacturer,
                                s->info.manufacturer, sizeof(s->info.manufacturer));
    (void)xhci_read_string_desc(dev, slot_id, ddesc.iProduct,
                                s->info.product, sizeof(s->info.product));

    /* 6. Configure endpoints & SET_CONFIGURATION when configuration present. */
    if (s->info.config_value != 0)
    {
        if (xhci_configure_endpoints(dev, s) == 0)
        {
            usb_setup_packet_t setcfg;
            setcfg.bmRequestType = USB_REQ_DIR_OUT | USB_REQ_TYPE_STANDARD | USB_REQ_RECIP_DEVICE;
            setcfg.bRequest      = USB_REQ_SET_CONFIGURATION;
            setcfg.wValue        = s->info.config_value;
            setcfg.wIndex        = 0;
            setcfg.wLength       = 0;
            if (xhci_control_xfer(dev, slot_id, &setcfg, NULL, 0) == 0)
                s->info.flags |= USB_DEV_FLAG_CONFIGURED;
        }
    }

    return 0;

fail_slot:
    s->in_use = 0;
    if (!dev->faulted)
    {
        (void)xhci_submit_cmd(dev, 0, 0,
                              (XHCI_TRB_DISABLE_SLOT << 10) |
                              ((uint32_t)slot_id << 24), NULL);
    }
    xhci_free_slot_resources(dev, s);
    return rc;
}

static xhci_slot_t *xhci_find_port_slot(xhci_dev_t *dev, uint32_t port)
{
    for (uint32_t i = 1u; i <= XHCI_MAX_SLOTS; i++)
    {
        if (dev->slots[i].in_use && dev->slots[i].port == port)
            return &dev->slots[i];
    }
    return NULL;
}

int xhci_rescan_ports(xhci_dev_t *dev)
{
    if (!dev || !dev->initialized || dev->faulted)
        return -EIO;

    dev->port_change_pending = 0;

    for (uint32_t p = 1u; p <= dev->max_ports; p++)
    {
        const uint32_t reg = dev->op_base + XHCI_OP_PORTSC_BASE +
                             (p - 1u) * XHCI_OP_PORT_STRIDE;
        uint32_t sc = 0;
        if (mmio_r32(dev, reg, &sc) < 0)
            return -EIO;

        const int connected = (sc & XHCI_PORTSC_CCS) != 0;
        xhci_slot_t *existing = xhci_find_port_slot(dev, p);

        if (!connected && existing)
        {
            const uint8_t sid = existing->slot_id;
            (void)xhci_submit_cmd(dev, 0, 0,
                                  (XHCI_TRB_DISABLE_SLOT << 10) |
                                  ((uint32_t)sid << 24), NULL);
            xhci_free_slot_resources(dev, existing);
            if (sc & XHCI_PORTSC_CHANGE_MASK)
                (void)mmio_w32(dev, reg, (sc & XHCI_PORTSC_PRESERVE) |
                                         (sc & XHCI_PORTSC_CHANGE_MASK));
        }
        else if (connected && !existing)
        {
            (void)xhci_enumerate_port(dev, p);
            if (dev->faulted)
                return -EIO;
        }
        else if (sc & XHCI_PORTSC_CHANGE_MASK)
        {
            (void)mmio_w32(dev, reg, (sc & XHCI_PORTSC_PRESERVE) |
                                     (sc & XHCI_PORTSC_CHANGE_MASK));
        }
    }

    uint32_t count = 0;
    for (uint32_t i = 1u; i <= XHCI_MAX_SLOTS; i++)
    {
        if (dev->slots[i].in_use)
            count++;
    }
    dev->attached_count = count;
    return (int)count;
}

int xhci_list_devices(const xhci_dev_t *dev, mupix_usb_dev_info_t *out,
                      uint32_t max_devs)
{
    if (!dev || !dev->initialized)
        return -EIO;
    if (!out && max_devs > 0)
        return -EINVAL;

    uint32_t n = 0;
    for (uint32_t i = 1u; i <= XHCI_MAX_SLOTS && n < max_devs; i++)
    {
        if (dev->slots[i].in_use)
            out[n++] = dev->slots[i].info;
    }
    return (int)n;
}

/* ------------------------------------------------------------------ */
/* Controller Init & Hardened Shutdown                                 */
/* ------------------------------------------------------------------ */

int xhci_init(xhci_dev_t *dev, mupix_drv_ctx_t *sdk)
{
    if (!dev || !sdk)
        return -EINVAL;

    memset(dev, 0, sizeof(*dev));
    dev->sdk = sdk;
    dev->dcbaa_dma.fd = -1;
    dev->erst_dma.fd = -1;
    dev->ev_ring_dma.fd = -1;
    dev->in_ctx_dma.fd = -1;
    dev->bounce_dma.fd = -1;
    dev->scratch_arr_dma.fd = -1;
    dev->scratch_pages_dma.fd = -1;
    dev->cmd_ring.dma.fd = -1;
    for (uint32_t i = 0; i <= XHCI_MAX_SLOTS; i++)
    {
        dev->slots[i].dev_ctx_dma.fd = -1;
        for (uint32_t dci = 0; dci < XHCI_MAX_DCI; dci++)
            dev->slots[i].ep_rings[dci].dma.fd = -1;
    }

    if (sdk->info.mmio_size < 0x1000u)
    {
        dev->dma_quiesced_ok = 1;
        return -ENODEV;
    }

    if (mupix_drv_mmio_map(sdk) < 0)
    {
        dev->dma_quiesced_ok = 1;
        return errno ? -errno : -EIO;
    }

    /* 1. Read Capability Registers. */
    uint32_t cap0 = 0, hcs1 = 0, hcs2 = 0, hcc1 = 0, dboff = 0, rtsoff = 0;
    if (mmio_r32(dev, XHCI_CAP_CAPLENGTH, &cap0) < 0 ||
        mmio_r32(dev, XHCI_CAP_HCSPARAMS1, &hcs1) < 0 ||
        mmio_r32(dev, XHCI_CAP_HCSPARAMS2, &hcs2) < 0 ||
        mmio_r32(dev, XHCI_CAP_HCCPARAMS1, &hcc1) < 0 ||
        mmio_r32(dev, XHCI_CAP_DBOFF, &dboff) < 0 ||
        mmio_r32(dev, XHCI_CAP_RTSOFF, &rtsoff) < 0)
    {
        xhci_shutdown(dev);
        return -EIO;
    }

    if (cap0 == 0 || cap0 == 0xFFFFFFFFu)
    {
        xhci_shutdown(dev);
        return -ENODEV;
    }

    dev->cap_len     = (uint8_t)(cap0 & 0xFFu);
    dev->hci_version = (uint16_t)(cap0 >> 16);
    dev->op_base     = dev->cap_len;
    dev->db_base     = dboff & ~0x3u;
    dev->rt_base     = rtsoff & ~0x1Fu;
    dev->max_slots   = hcs1 & 0xFFu;
    dev->max_ports   = (hcs1 >> 24) & 0xFFu;
    dev->ctx_size    = (hcc1 & (1u << 2)) ? 64u : 32u;
    dev->max_scratchpads = (((hcs2 >> 21) & 0x1Fu) << 5) | ((hcs2 >> 27) & 0x1Fu);

    if (dev->cap_len < 0x20u || dev->max_slots == 0 || dev->max_ports == 0 ||
        dev->op_base + XHCI_OP_PORTSC_BASE + dev->max_ports * XHCI_OP_PORT_STRIDE >
            sdk->info.mmio_size ||
        dev->rt_base + XHCI_IR0_OFF + 0x20u > sdk->info.mmio_size ||
        dev->db_base + 4u > sdk->info.mmio_size)
    {
        xhci_shutdown(dev);
        return -ENODEV;
    }

    if (dev->max_slots > XHCI_MAX_SLOTS)
        dev->max_slots = XHCI_MAX_SLOTS;
    if (dev->db_base + ((dev->max_slots + 1u) << 2) > sdk->info.mmio_size)
    {
        xhci_shutdown(dev);
        return -ENODEV;
    }

    /* 2. Claim ownership from BIOS/UEFI firmware (USBLEGSUP) if present. */
    const uint32_t xecp = ((hcc1 >> 16) & 0xFFFFu) << 2;
    if (xecp != 0)
        xhci_bios_handoff(dev, xecp);

    /* 3. Wait for CNR=0, halt, and reset the controller. */
    if (xhci_wait_op_bits(dev, XHCI_OP_USBSTS, XHCI_STS_CNR, 0) < 0 ||
        xhci_halt_and_reset(dev) < 0)
    {
        xhci_shutdown(dev);
        return -EIO;
    }

    /* Verify 4 KiB page size support (PAGESIZE bit 0). */
    uint32_t pagesize = 0;
    if (mmio_r32(dev, dev->op_base + XHCI_OP_PAGESIZE, &pagesize) < 0 ||
        (pagesize & 1u) == 0)
    {
        xhci_shutdown(dev);
        return -ENODEV;
    }

    /* 4. Allocate core DMA structures (DCBAA, Command/Event rings, ERST, InputCtx, Bounce). */
    if (mupix_drv_dma_alloc(sdk, XHCI_PAGE_SIZE, &dev->dcbaa_dma) < 0 ||
        mupix_drv_dma_alloc(sdk, XHCI_PAGE_SIZE, &dev->erst_dma) < 0 ||
        mupix_drv_dma_alloc(sdk, XHCI_PAGE_SIZE, &dev->ev_ring_dma) < 0 ||
        mupix_drv_dma_alloc(sdk, XHCI_PAGE_SIZE, &dev->in_ctx_dma) < 0 ||
        mupix_drv_dma_alloc(sdk, XHCI_BOUNCE_BYTES, &dev->bounce_dma) < 0 ||
        xhci_ring_alloc(dev, &dev->cmd_ring) < 0)
    {
        xhci_shutdown(dev);
        return -ENOMEM;
    }

    memset(dev->dcbaa_dma.virt, 0, XHCI_PAGE_SIZE);
    memset(dev->erst_dma.virt, 0, XHCI_PAGE_SIZE);
    memset(dev->ev_ring_dma.virt, 0, XHCI_PAGE_SIZE);
    memset(dev->in_ctx_dma.virt, 0, XHCI_PAGE_SIZE);
    memset(dev->bounce_dma.virt, 0, XHCI_BOUNCE_BYTES);

    /* Optional Scratchpad Buffers (DCBAA[0]). */
    if (dev->max_scratchpads > 0)
    {
        uint32_t nsp = dev->max_scratchpads;
        if (nsp > XHCI_MAX_SCRATCHPADS)
        {
            xhci_shutdown(dev);
            return -ENOMEM;
        }
        if (mupix_drv_dma_alloc(sdk, XHCI_PAGE_SIZE, &dev->scratch_arr_dma) < 0 ||
            mupix_drv_dma_alloc(sdk, (size_t)nsp * XHCI_PAGE_SIZE,
                                &dev->scratch_pages_dma) < 0)
        {
            xhci_shutdown(dev);
            return -ENOMEM;
        }
        memset(dev->scratch_arr_dma.virt, 0, XHCI_PAGE_SIZE);
        memset(dev->scratch_pages_dma.virt, 0, (size_t)nsp * XHCI_PAGE_SIZE);

        uint64_t *arr = (uint64_t *)dev->scratch_arr_dma.virt;
        for (uint32_t i = 0; i < nsp; i++)
            arr[i] = dev->scratch_pages_dma.phys + ((uint64_t)i << 12);

        uint64_t *dcbaa = (uint64_t *)dev->dcbaa_dma.virt;
        dcbaa[0] = dev->scratch_arr_dma.phys;
    }

    /* Set up ERST (1 segment covering ev_ring_dma) and Event Ring state. */
    xhci_erste_t *erst = (xhci_erste_t *)dev->erst_dma.virt;
    erst[0].ring_base = dev->ev_ring_dma.phys;
    erst[0].ring_size = XHCI_RING_TRBS;
    erst[0].reserved  = 0;

    dev->ev_ring    = (volatile xhci_trb_t *)dev->ev_ring_dma.virt;
    dev->ev_dequeue = 0;
    dev->ev_cycle   = 1u;
    dev->use_irq    = (sdk->info.irq != 0) ? 1u : 0u;

    xhci_mb_release();

    /*
     * Mark DMA programmed BEFORE handing DCBAA/CRCR/ERST physical addresses
     * to the controller so any later failure halts/resets hardware and
     * quarantines DMA pages if halt/reset fails.
     */
    dev->dma_programmed = 1;

    const uint32_t ir0 = dev->rt_base + XHCI_IR0_OFF;
    if (mmio_w32(dev, dev->op_base + XHCI_OP_CONFIG, dev->max_slots) < 0 ||
        mmio_w64(dev, dev->op_base + XHCI_OP_DCBAAP, dev->dcbaa_dma.phys) < 0 ||
        mmio_w64(dev, dev->op_base + XHCI_OP_CRCR, dev->cmd_ring.phys | 1ULL) < 0 ||
        mmio_w32(dev, ir0 + XHCI_IR_ERSTSZ, 1u) < 0 ||
        mmio_w64(dev, ir0 + XHCI_IR_ERDP, dev->ev_ring_dma.phys | XHCI_ERDP_EHB) < 0 ||
        mmio_w64(dev, ir0 + XHCI_IR_ERSTBA, dev->erst_dma.phys) < 0 ||
        mmio_w32(dev, ir0 + XHCI_IR_IMOD, 0u) < 0 ||
        mmio_w32(dev, ir0 + XHCI_IR_IMAN,
                 XHCI_IMAN_IP | (dev->use_irq ? XHCI_IMAN_IE : 0u)) < 0)
    {
        xhci_shutdown(dev);
        return -EIO;
    }

    /* 5. Start the host controller (RS = 1, INTE if IRQ enabled) and wait HCH=0. */
    const uint32_t start_cmd = XHCI_CMD_RS | (dev->use_irq ? XHCI_CMD_INTE : 0u);
    if (mmio_w32(dev, dev->op_base + XHCI_OP_USBCMD, start_cmd) < 0 ||
        xhci_wait_op_bits(dev, XHCI_OP_USBSTS, XHCI_STS_HCH, 0) < 0)
    {
        xhci_shutdown(dev);
        return -EIO;
    }

    /* 6. Verify Command Ring + Event Ring with a No-Op Command! */
    int rc = xhci_submit_cmd(dev, 0, 0, (XHCI_TRB_NOOP_CMD << 10), NULL);
    if (rc < 0)
    {
        xhci_shutdown(dev);
        return rc;
    }

    dev->initialized = 1;

    /* 7. Enumerate all currently attached root-hub USB devices. */
    rc = xhci_rescan_ports(dev);
    if (rc < 0)
    {
        xhci_shutdown(dev);
        return rc;
    }

    return 0;
}

void xhci_shutdown(xhci_dev_t *dev)
{
    if (!dev)
        return;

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
            if (xhci_halt_and_reset(dev) == 0)
                quiesce_safe = 1;
        }

        if (quiesce_safe && alive)
        {
            dev->dma_quiesced_ok =
                (mupix_drv_dma_quiesce(dev->sdk) == 0) ? 1u : 0u;
        }
        else if (!dev->dma_programmed)
        {
            dev->dma_quiesced_ok = 1u;
        }
        else
        {
            /*
             * Halt/reset failed or device was revoked while DMA rings were live:
             * release claim WITHOUT quiescing DMA first so the kernel immediately
             * quarantines the device and every DMA page out of the PMM free list.
             */
            dev->dma_quiesced_ok = 0u;
            mupix_drv_release_unquiesced(dev->sdk);
        }

        for (uint32_t i = 1u; i <= XHCI_MAX_SLOTS; i++)
            xhci_free_slot_resources(dev, &dev->slots[i]);

        xhci_ring_free(dev, &dev->cmd_ring);
        if (dev->scratch_pages_dma.fd >= 0)
            (void)mupix_drv_dma_free(dev->sdk, &dev->scratch_pages_dma);
        if (dev->scratch_arr_dma.fd >= 0)
            (void)mupix_drv_dma_free(dev->sdk, &dev->scratch_arr_dma);
        if (dev->bounce_dma.fd >= 0)
            (void)mupix_drv_dma_free(dev->sdk, &dev->bounce_dma);
        if (dev->in_ctx_dma.fd >= 0)
            (void)mupix_drv_dma_free(dev->sdk, &dev->in_ctx_dma);
        if (dev->ev_ring_dma.fd >= 0)
            (void)mupix_drv_dma_free(dev->sdk, &dev->ev_ring_dma);
        if (dev->erst_dma.fd >= 0)
            (void)mupix_drv_dma_free(dev->sdk, &dev->erst_dma);
        if (dev->dcbaa_dma.fd >= 0)
            (void)mupix_drv_dma_free(dev->sdk, &dev->dcbaa_dma);
        (void)mupix_drv_mmio_unmap(dev->sdk);
    }

    dev->ev_ring = NULL;
    dev->attached_count = 0;
    dev->dma_programmed = 0;
}
