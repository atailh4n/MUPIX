// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * drivers/usb_msc/usb_msc_core.c - Portable USB Mass Storage Bulk-Only
 * Transport (BBB) + SCSI block engine (MUPIX 0.8-C).
 *
 * Zero kernel headers, zero global mutable state, zero 64-bit integer
 * divisions (uses lba_shift bit shifts so i386, amd64, and riscv64 all link
 * cleanly).
 */
#include "usb_msc_core.h"

#include <errno.h>
#include <string.h>

static uint32_t rd32_be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static uint64_t rd64_be(const uint8_t *p)
{
    return ((uint64_t)rd32_be(p) << 32) | (uint64_t)rd32_be(p + 4);
}

static void wr16_be(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)((v >> 8) & 0xFFu);
    p[1] = (uint8_t)(v & 0xFFu);
}

static void wr32_be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static void wr64_be(uint8_t *p, uint64_t v)
{
    wr32_be(p, (uint32_t)(v >> 32));
    wr32_be(p + 4, (uint32_t)(v & 0xFFFFFFFFu));
}

static void copy_trimmed_ascii(char *dst, size_t cap, const uint8_t *src,
                               size_t src_len)
{
    if (!dst || cap == 0)
        return;
    size_t n = src_len;
    if (n >= cap)
        n = cap - 1u;
    while (n > 0 && (src[n - 1u] == ' ' || src[n - 1u] == '\0'))
        n--;
    for (size_t i = 0; i < n; i++)
    {
        const uint8_t c = src[i];
        dst[i] = (c >= 0x20u && c <= 0x7Eu) ? (char)c : ' ';
    }
    dst[n] = '\0';
}

int usb_msc_is_bbb_device(const mupix_usb_dev_info_t *dev,
                          uint8_t *ep_in_out, uint8_t *ep_out_out)
{
    if (!dev)
        return 0;
    if (dev->iface_class != USB_CLASS_MASS_STOR ||
        dev->iface_subclass != USB_MSC_SUBCLASS_SCSI ||
        dev->iface_protocol != USB_MSC_PROTO_BBB)
        return 0;

    uint8_t ep_in = 0, ep_out = 0;
    for (uint8_t i = 0; i < dev->num_endpoints && i < USB_DEV_MAX_ENDPOINTS; i++)
    {
        const mupix_usb_ep_info_t *ep = &dev->endpoints[i];
        if ((ep->attr & 0x03u) != USB_EP_TYPE_BULK)
            continue;
        if ((ep->addr & 0x80u) != 0 && ep_in == 0)
            ep_in = ep->addr;
        else if ((ep->addr & 0x80u) == 0 && ep_out == 0)
            ep_out = ep->addr;
    }

    if (ep_in == 0 || ep_out == 0)
        return 0;
    if (ep_in_out)
        *ep_in_out = ep_in;
    if (ep_out_out)
        *ep_out_out = ep_out;
    return 1;
}

static void usb_msc_clear_halt(usb_msc_dev_t *dev, uint8_t ep_addr)
{
    if (!dev || !dev->tr)
        return;
    if (dev->tr->reset_ep)
        (void)dev->tr->reset_ep(dev->tr_ctx, dev->slot_id, ep_addr);
    if (dev->tr->control_xfer)
    {
        usb_setup_packet_t clr;
        clr.bmRequestType = USB_REQ_DIR_OUT | USB_REQ_TYPE_STANDARD | USB_REQ_RECIP_EP;
        clr.bRequest      = USB_REQ_CLEAR_FEATURE;
        clr.wValue        = USB_FEAT_ENDPOINT_HALT;
        clr.wIndex        = ep_addr;
        clr.wLength       = 0;
        (void)dev->tr->control_xfer(dev->tr_ctx, dev->slot_id, &clr, NULL, 0);
    }
}

/* Bulk-Only Mass Storage Reset Recovery (USB MSC BBB Spec Section 5.3.4). */
static void usb_msc_reset_recovery(usb_msc_dev_t *dev)
{
    if (!dev || !dev->tr)
        return;
    dev->resets_done++;
    if (dev->tr->control_xfer)
    {
        usb_setup_packet_t rst;
        rst.bmRequestType = USB_REQ_DIR_OUT | USB_REQ_TYPE_CLASS | USB_REQ_RECIP_IFACE;
        rst.bRequest      = USB_MSC_REQ_RESET;
        rst.wValue        = 0;
        rst.wIndex        = dev->iface_num;
        rst.wLength       = 0;
        (void)dev->tr->control_xfer(dev->tr_ctx, dev->slot_id, &rst, NULL, 0);
    }
    usb_msc_clear_halt(dev, dev->ep_in);
    usb_msc_clear_halt(dev, dev->ep_out);
}

static int usb_msc_request_sense(usb_msc_dev_t *dev)
{
    uint8_t cdb[6];
    uint8_t sense[18];
    memset(cdb, 0, sizeof(cdb));
    memset(sense, 0, sizeof(sense));
    cdb[0] = SCSI_OP_REQUEST_SENSE;
    cdb[4] = sizeof(sense);

    uint32_t got = 0;
    const int rc = usb_msc_scsi_cmd(dev, cdb, sizeof(cdb), 1,
                                    sense, sizeof(sense), &got);
    if (rc == 0 && got >= 14u)
    {
        dev->last_sense_key = sense[2] & 0x0Fu;
        dev->last_asc       = sense[12];
        dev->last_ascq      = sense[13];
        return 0;
    }
    return -EIO;
}

int usb_msc_scsi_cmd(usb_msc_dev_t *dev, const uint8_t *cdb, uint8_t cdb_len,
                     int is_in, void *data, uint32_t data_len,
                     uint32_t *actual_out)
{
    if (!dev || !dev->tr || !dev->tr->bulk_xfer || !cdb ||
        cdb_len == 0 || cdb_len > 16u)
        return -EINVAL;
    if (data_len > 0 && !data)
        return -EINVAL;
    if (actual_out)
        *actual_out = 0;

    const uint32_t tag = ++dev->next_tag;
    usb_msc_cbw_t cbw;
    memset(&cbw, 0, sizeof(cbw));
    cbw.signature = USB_MSC_CBW_SIG;
    cbw.tag       = tag;
    cbw.data_len  = data_len;
    cbw.flags     = (data_len > 0 && is_in) ? USB_MSC_CBW_FLAG_IN : USB_MSC_CBW_FLAG_OUT;
    cbw.lun       = dev->lun & 0x0Fu;
    cbw.cb_len    = cdb_len;
    memcpy(cbw.cb, cdb, cdb_len);

    /* 1. Command Transport (31-byte CBW on Bulk OUT). */
    int rc = dev->tr->bulk_xfer(dev->tr_ctx, dev->slot_id, dev->ep_out,
                                &cbw, sizeof(cbw));
    if (rc < 0)
    {
        dev->io_errors++;
        usb_msc_reset_recovery(dev);
        return rc;
    }

    /* 2. Optional Data Transport (Bulk IN or Bulk OUT). */
    uint32_t xferred = 0;
    if (data_len > 0)
    {
        const uint8_t ep = is_in ? dev->ep_in : dev->ep_out;
        rc = dev->tr->bulk_xfer(dev->tr_ctx, dev->slot_id, ep, data, data_len);
        if (rc == -EPIPE)
        {
            /* BBB Section 6.7: clear halt on stalled data endpoint, then read CSW! */
            usb_msc_clear_halt(dev, ep);
        }
        else if (rc < 0)
        {
            dev->io_errors++;
            usb_msc_reset_recovery(dev);
            return rc;
        }
        else
        {
            xferred = (uint32_t)rc;
        }
    }

    /* 3. Status Transport (13-byte CSW on Bulk IN). */
    usb_msc_csw_t csw;
    memset(&csw, 0, sizeof(csw));
    rc = dev->tr->bulk_xfer(dev->tr_ctx, dev->slot_id, dev->ep_in,
                            &csw, sizeof(csw));
    if (rc == -EPIPE)
    {
        /* BBB Section 6.7.2: clear Bulk IN halt and retry CSW once. */
        usb_msc_clear_halt(dev, dev->ep_in);
        rc = dev->tr->bulk_xfer(dev->tr_ctx, dev->slot_id, dev->ep_in,
                                &csw, sizeof(csw));
    }
    if (rc != (int)sizeof(csw) ||
        csw.signature != USB_MSC_CSW_SIG ||
        csw.tag != tag ||
        csw.status == USB_MSC_CSW_PHASE_ERR)
    {
        dev->io_errors++;
        usb_msc_reset_recovery(dev);
        return -EIO;
    }

    if (csw.status != USB_MSC_CSW_PASS)
    {
        dev->io_errors++;
        return -EIO;
    }

    if (data_len > 0 && csw.residue <= data_len)
    {
        const uint32_t by_res = data_len - csw.residue;
        if (by_res < xferred)
            xferred = by_res;
    }
    if (actual_out)
        *actual_out = xferred;
    return 0;
}

static int power_of_two_shift(uint32_t v, uint8_t *shift_out)
{
    if (v < 512u || v > 4096u || (v & (v - 1u)) != 0)
        return -1;
    uint8_t s = 0;
    while ((1u << s) < v)
        s++;
    *shift_out = s;
    return 0;
}

int usb_msc_init(usb_msc_dev_t *dev, const usb_msc_transport_t *tr, void *tr_ctx,
                 uint8_t slot_id, uint8_t iface_num,
                 uint8_t ep_in, uint8_t ep_out)
{
    if (!dev || !tr || !tr->control_xfer || !tr->bulk_xfer ||
        slot_id == 0 || ep_in == 0 || ep_out == 0)
        return -EINVAL;

    memset(dev, 0, sizeof(*dev));
    dev->tr        = tr;
    dev->tr_ctx    = tr_ctx;
    dev->slot_id   = slot_id;
    dev->iface_num = iface_num;
    dev->ep_in     = ep_in;
    dev->ep_out    = ep_out;
    dev->lun       = 0;

    /* 1. GET_MAX_LUN (STALL allowed by BBB spec -> single LUN 0). */
    uint8_t max_lun = 0;
    usb_setup_packet_t get_lun;
    get_lun.bmRequestType = USB_REQ_DIR_IN | USB_REQ_TYPE_CLASS | USB_REQ_RECIP_IFACE;
    get_lun.bRequest      = USB_MSC_REQ_GET_MAX_LUN;
    get_lun.wValue        = 0;
    get_lun.wIndex        = iface_num;
    get_lun.wLength       = 1;
    if (tr->control_xfer(tr_ctx, slot_id, &get_lun, &max_lun, 1) == 1 &&
        max_lun < 16u)
    {
        dev->max_lun = max_lun;
    }

    /* 2. SCSI INQUIRY (36 bytes). */
    uint8_t inq_cdb[6];
    uint8_t inq[36];
    memset(inq_cdb, 0, sizeof(inq_cdb));
    memset(inq, 0, sizeof(inq));
    inq_cdb[0] = SCSI_OP_INQUIRY;
    inq_cdb[4] = sizeof(inq);

    uint32_t got = 0;
    int rc = usb_msc_scsi_cmd(dev, inq_cdb, sizeof(inq_cdb), 1,
                              inq, sizeof(inq), &got);
    if (rc < 0 || got < 36u)
        return rc < 0 ? rc : -EIO;

    /* Require Direct-Access Block Device (PDT == 0x00). */
    if ((inq[0] & 0x1Fu) != 0x00u)
        return -ENODEV;

    copy_trimmed_ascii(dev->vendor, sizeof(dev->vendor), inq + 8, 8);
    copy_trimmed_ascii(dev->product, sizeof(dev->product), inq + 16, 16);
    copy_trimmed_ascii(dev->revision, sizeof(dev->revision), inq + 32, 4);

    /* 3. TEST UNIT READY with REQUEST SENSE recovery (clears UNIT ATTENTION). */
    int ready = 0;
    uint8_t tur_cdb[6];
    memset(tur_cdb, 0, sizeof(tur_cdb));
    tur_cdb[0] = SCSI_OP_TEST_UNIT_READY;
    for (int attempt = 0; attempt < 6; attempt++)
    {
        if (usb_msc_scsi_cmd(dev, tur_cdb, sizeof(tur_cdb), 0, NULL, 0, NULL) == 0)
        {
            ready = 1;
            break;
        }
        (void)usb_msc_request_sense(dev);
        if (dev->last_sense_key != SCSI_SK_UNIT_ATTENTION &&
            dev->last_sense_key != SCSI_SK_NOT_READY &&
            dev->last_sense_key != SCSI_SK_RECOVERED)
            break;
    }
    if (!ready)
        return -ENODEV;

    /* 4. READ CAPACITY (10) -> fallback to READ CAPACITY (16) for >2 TiB drives. */
    uint8_t cap10_cdb[10];
    uint8_t cap10[8];
    memset(cap10_cdb, 0, sizeof(cap10_cdb));
    memset(cap10, 0, sizeof(cap10));
    cap10_cdb[0] = SCSI_OP_READ_CAP_10;

    rc = usb_msc_scsi_cmd(dev, cap10_cdb, sizeof(cap10_cdb), 1,
                          cap10, sizeof(cap10), &got);
    if (rc < 0 || got < sizeof(cap10))
        return rc < 0 ? rc : -EIO;

    const uint32_t last_lba32 = rd32_be(cap10);
    uint32_t blk_len = rd32_be(cap10 + 4);
    uint64_t last_lba = last_lba32;

    if (last_lba32 == 0xFFFFFFFFu)
    {
        uint8_t cap16_cdb[16];
        uint8_t cap16[32];
        memset(cap16_cdb, 0, sizeof(cap16_cdb));
        memset(cap16, 0, sizeof(cap16));
        cap16_cdb[0] = SCSI_OP_SERVICE_ACT_IN;
        cap16_cdb[1] = SCSI_SA_READ_CAP_16;
        wr32_be(cap16_cdb + 10, sizeof(cap16));

        rc = usb_msc_scsi_cmd(dev, cap16_cdb, sizeof(cap16_cdb), 1,
                              cap16, sizeof(cap16), &got);
        if (rc < 0 || got < 12u)
            return rc < 0 ? rc : -EIO;
        last_lba = rd64_be(cap16);
        blk_len = rd32_be(cap16 + 8);
        dev->use_16byte_rw = 1u;
    }

    if (last_lba == ~0ULL || power_of_two_shift(blk_len, &dev->lba_shift) < 0)
        return -ENODEV;

    dev->sector_size = blk_len;
    dev->sector_count = last_lba + 1ULL;

    /* 5. Best-effort MODE SENSE (6) to detect hardware Write-Protect bit. */
    uint8_t ms_cdb[6];
    uint8_t ms_hdr[4];
    memset(ms_cdb, 0, sizeof(ms_cdb));
    memset(ms_hdr, 0, sizeof(ms_hdr));
    ms_cdb[0] = SCSI_OP_MODE_SENSE_6;
    ms_cdb[2] = 0x3Fu; /* All mode pages */
    ms_cdb[4] = sizeof(ms_hdr);
    if (usb_msc_scsi_cmd(dev, ms_cdb, sizeof(ms_cdb), 1,
                         ms_hdr, sizeof(ms_hdr), &got) == 0 && got >= 3u)
    {
        if (ms_hdr[2] & 0x80u)
            dev->read_only = 1u;
    }

    dev->initialized = 1u;
    return 0;
}

static int usb_msc_rw(usb_msc_dev_t *dev, int is_write, uint64_t lba,
                      uint32_t sectors, uint8_t *buf)
{
    if (!dev || !dev->initialized)
        return -ENODEV;
    if (sectors == 0)
        return 0;
    if (!buf)
        return -EINVAL;
    if (is_write && dev->read_only)
        return -EROFS;
    if (lba > dev->sector_count || sectors > dev->sector_count - lba)
        return -ERANGE;

    const uint32_t max_chunk = USB_IPC_MAX_BYTES >> dev->lba_shift;
    if (max_chunk == 0)
        return -EIO;

    uint32_t done = 0;
    while (done < sectors)
    {
        uint32_t chunk = sectors - done;
        if (chunk > max_chunk)
            chunk = max_chunk;
        if (chunk > 0xFFFFu)
            chunk = 0xFFFFu;

        const uint64_t cur_lba = lba + done;
        const uint32_t bytes = chunk << dev->lba_shift;
        uint8_t *ptr = buf + ((size_t)done << dev->lba_shift);

        uint8_t cdb[16];
        uint8_t cdb_len;
        memset(cdb, 0, sizeof(cdb));

        if (dev->use_16byte_rw || cur_lba + chunk > 0xFFFFFFFFULL)
        {
            cdb[0] = is_write ? SCSI_OP_WRITE_16 : SCSI_OP_READ_16;
            wr64_be(cdb + 2, cur_lba);
            wr32_be(cdb + 10, chunk);
            cdb_len = 16u;
        }
        else
        {
            cdb[0] = is_write ? SCSI_OP_WRITE_10 : SCSI_OP_READ_10;
            wr32_be(cdb + 2, (uint32_t)cur_lba);
            wr16_be(cdb + 7, (uint16_t)chunk);
            cdb_len = 10u;
        }

        uint32_t actual = 0;
        const int rc = usb_msc_scsi_cmd(dev, cdb, cdb_len, !is_write,
                                        ptr, bytes, &actual);
        if (rc < 0)
        {
            (void)usb_msc_request_sense(dev);
            if (is_write && dev->last_sense_key == SCSI_SK_DATA_PROTECT)
            {
                dev->read_only = 1u;
                return -EROFS;
            }
            return rc;
        }
        if (actual != bytes)
            return -EIO;

        done += chunk;
    }

    if (is_write)
        dev->writes_ok++;
    else
        dev->reads_ok++;
    return 0;
}

int usb_msc_read(usb_msc_dev_t *dev, uint64_t lba, uint32_t sectors, void *dst)
{
    return usb_msc_rw(dev, 0, lba, sectors, (uint8_t *)dst);
}

int usb_msc_write(usb_msc_dev_t *dev, uint64_t lba, uint32_t sectors,
                  const void *src)
{
    return usb_msc_rw(dev, 1, lba, sectors, (uint8_t *)(uintptr_t)src);
}

int usb_msc_flush(usb_msc_dev_t *dev)
{
    if (!dev || !dev->initialized)
        return -ENODEV;

    uint8_t cdb[10];
    memset(cdb, 0, sizeof(cdb));
    cdb[0] = SCSI_OP_SYNC_CACHE_10;

    const int rc = usb_msc_scsi_cmd(dev, cdb, sizeof(cdb), 0, NULL, 0, NULL);
    if (rc == 0)
        dev->flushes_ok++;
    return rc;
}
