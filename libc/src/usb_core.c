// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * libc/src/usb_core.c - Portable USB Core descriptor parsers and IPC v2
 * host-controller client library (MUPIX 0.8-B).
 */
#include <usb_core.h>

#include <errno.h>
#include <string.h>

static uint16_t rd16_le(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

/*
 * Parse a raw USB Configuration Descriptor (header + Interface + Endpoint
 * descriptors) into @dev.  Walks strictly within min(len, wTotalLength),
 * rejecting zero-length or truncated descriptors without infinite loops.
 * Only alternate setting 0 interfaces are selected by default.
 */
int usb_parse_config_desc(const uint8_t *buf, size_t len,
                          mupix_usb_dev_info_t *dev)
{
    if (!buf || !dev || len < sizeof(usb_config_desc_t))
        return -EINVAL;

    const uint8_t cfg_len = buf[0];
    const uint8_t cfg_type = buf[1];
    if (cfg_len < sizeof(usb_config_desc_t) || cfg_type != USB_DESC_CONFIG)
        return -EINVAL;

    const uint16_t total = rd16_le(buf + 2);
    size_t limit = len;
    if (total < cfg_len)
        return -EINVAL;
    if ((size_t)total < limit)
        limit = (size_t)total;

    dev->num_interfaces = buf[4];
    dev->config_value = buf[5];
    dev->num_endpoints = 0;
    dev->iface_class = 0;
    dev->iface_subclass = 0;
    dev->iface_protocol = 0;
    dev->iface_number = 0;
    memset(dev->endpoints, 0, sizeof(dev->endpoints));

    int have_primary_iface = 0;
    int active_alt0 = 0;
    size_t off = cfg_len;

    while (off + 2u <= limit)
    {
        const uint8_t dlen = buf[off];
        const uint8_t dtype = buf[off + 1u];

        if (dlen < 2u || off + dlen > limit)
            break;

        if (dtype == USB_DESC_INTERFACE && dlen >= sizeof(usb_interface_desc_t))
        {
            const uint8_t iface_num = buf[off + 2u];
            const uint8_t alt = buf[off + 3u];
            const uint8_t cls = buf[off + 5u];
            const uint8_t sub = buf[off + 6u];
            const uint8_t proto = buf[off + 7u];

            active_alt0 = (alt == 0);
            if (active_alt0 && !have_primary_iface)
            {
                dev->iface_number = iface_num;
                dev->iface_class = cls;
                dev->iface_subclass = sub;
                dev->iface_protocol = proto;
                have_primary_iface = 1;
            }
        }
        else if (dtype == USB_DESC_ENDPOINT && active_alt0 &&
                 dlen >= sizeof(usb_endpoint_desc_t))
        {
            const uint8_t ep_addr = buf[off + 2u];
            const uint8_t attr = buf[off + 3u];
            const uint16_t mps = (uint16_t)(rd16_le(buf + off + 4u) & 0x07FFu);
            const uint8_t interval = buf[off + 6u];
            const uint8_t ep_num = ep_addr & 0x0Fu;

            if (ep_num != 0 && mps > 0 &&
                dev->num_endpoints < USB_DEV_MAX_ENDPOINTS)
            {
                /* Avoid duplicate DCI entries if descriptors repeat. */
                const uint8_t dci = usb_ep_to_dci(ep_addr);
                int dup = 0;
                for (uint8_t i = 0; i < dev->num_endpoints; i++)
                {
                    if (dev->endpoints[i].dci == dci)
                    {
                        dup = 1;
                        break;
                    }
                }
                if (!dup)
                {
                    mupix_usb_ep_info_t *ep = &dev->endpoints[dev->num_endpoints++];
                    ep->addr = ep_addr;
                    ep->attr = (uint8_t)(attr & 0x03u);
                    ep->max_packet = mps;
                    ep->interval = interval;
                    ep->dci = dci;
                    ep->reserved = 0;
                }
            }
        }

        off += dlen;
    }

    return 0;
}

void usb_utf16le_to_ascii(const uint8_t *desc, size_t desc_len,
                          char *out, size_t out_cap)
{
    if (!out || out_cap == 0)
        return;
    out[0] = '\0';
    if (!desc || desc_len < 2u)
        return;

    const uint8_t b_len = desc[0];
    const uint8_t b_type = desc[1];
    if (b_type != USB_DESC_STRING || b_len < 2u)
        return;

    size_t limit = desc_len;
    if ((size_t)b_len < limit)
        limit = (size_t)b_len;

    size_t pos = 0;
    for (size_t i = 2u; i + 1u < limit && pos + 1u < out_cap; i += 2u)
    {
        const uint16_t ch = rd16_le(desc + i);
        if (ch == 0)
            break;
        out[pos++] = (ch >= 0x20u && ch <= 0x7Eu) ? (char)ch : '?';
    }
    while (pos > 0 && out[pos - 1u] == ' ')
        pos--;
    out[pos] = '\0';
}

const char *usb_speed_name(uint32_t speed)
{
    switch (speed)
    {
    case USB_SPEED_LOW:    return "LS 1.5M";
    case USB_SPEED_FULL:   return "FS 12M";
    case USB_SPEED_HIGH:   return "HS 480M";
    case USB_SPEED_SUPER:  return "SS 5G";
    case USB_SPEED_SUPERP: return "SS+ 10G";
    default:               return "unknown";
    }
}

const char *usb_class_name(uint8_t cls, uint8_t sub, uint8_t proto)
{
    switch (cls)
    {
    case USB_CLASS_HID:
        if (sub == 0x01u && proto == 0x01u)
            return "HID Keyboard";
        if (sub == 0x01u && proto == 0x02u)
            return "HID Mouse";
        return "HID";
    case USB_CLASS_MASS_STOR:
        return "Mass Storage";
    case USB_CLASS_HUB:
        return "Hub";
    case USB_CLASS_AUDIO:
        return "Audio";
    case USB_CLASS_CDC:
        return "CDC";
    case USB_CLASS_VENDOR:
        return "Vendor";
    default:
        return "USB Device";
    }
}

#ifndef USB_CORE_HOST_PURE

#include <ipc.h>
#include <sys/mman.h>
#include <unistd.h>

static void *alloc_shm_window(size_t size)
{
    void *hint = mmap(0, size, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (hint == MAP_FAILED)
        return 0;
    if (munmap(hint, size) < 0)
        return 0;
    return hint;
}

int usb_client_open(usb_client_t *c, const char *svc_name)
{
    if (!c || !svc_name || !svc_name[0])
    {
        errno = EINVAL;
        return -1;
    }

    memset(c, 0, sizeof(*c));
    c->ep = -1;
    c->shm_fd = -1;

    c->ep = service_open(svc_name, ACCESS_IPC_CALL);
    if (c->ep < 0)
        return -1;

    c->shm_size = USB_IPC_MAX_BYTES;
    c->shm_fd = shm_create(c->shm_size);
    if (c->shm_fd < 0)
    {
        usb_client_close(c);
        return -1;
    }

    c->shm_buf = alloc_shm_window(c->shm_size);
    if (!c->shm_buf || shm_map(c->shm_fd, c->shm_buf, SHM_WRITABLE) < 0)
    {
        c->shm_buf = 0;
        usb_client_close(c);
        return -1;
    }

    mupix_ipc_msg_t msg;
    ipc_msg_init(&msg, USB_V2_IPC_PROTO);
    msg.words[0] = usb_v2_pack_req0(USB_V2_OP_CTRL_INFO, 0, 0, 0);
    if (ipc_call_v2(c->ep, &msg) < 0)
    {
        usb_client_close(c);
        return -1;
    }

    const int64_t st = (int64_t)msg.words[0];
    if (st < 0)
    {
        errno = (int)(-st);
        usb_client_close(c);
        return -1;
    }

    c->max_ports      = (uint16_t)(msg.words[1] & 0xFFFFu);
    c->max_slots      = (uint16_t)((msg.words[1] >> 16) & 0xFFFFu);
    c->hci_version    = (uint16_t)((msg.words[1] >> 32) & 0xFFFFu);
    c->attached_count = (uint32_t)(msg.words[2] & 0xFFFFu);
    c->ctx_size       = (uint16_t)((msg.words[2] >> 16) & 0xFFFFu);
    c->dev_id         = (uint32_t)(msg.words[3] & 0xFFFFu);
    c->dev_gen        = (uint32_t)((msg.words[3] >> 16) & 0xFFFFu);
    c->owner_gen      = (uint32_t)(msg.words[3] >> 32);
    return 0;
}

void usb_client_close(usb_client_t *c)
{
    if (!c)
        return;
    if (c->shm_buf)
    {
        (void)shm_unmap(c->shm_buf);
        c->shm_buf = 0;
    }
    if (c->shm_fd >= 0)
    {
        close(c->shm_fd);
        c->shm_fd = -1;
    }
    if (c->ep >= 0)
    {
        close(c->ep);
        c->ep = -1;
    }
}

int usb_client_list_devs(usb_client_t *c, mupix_usb_dev_info_t *out,
                         uint32_t max_devs)
{
    if (!c || c->ep < 0 || c->shm_fd < 0 || !c->shm_buf || (!out && max_devs > 0))
    {
        errno = EINVAL;
        return -1;
    }

    const uint32_t cap = (uint32_t)(c->shm_size / sizeof(mupix_usb_dev_info_t));
    uint32_t want = max_devs;
    if (want > cap)
        want = cap;

    mupix_ipc_msg_t msg;
    ipc_msg_init(&msg, USB_V2_IPC_PROTO);
    msg.words[0] = usb_v2_pack_req0(USB_V2_OP_LIST_DEVS, 0, 0, 0);
    msg.words[1] = want;
    msg.words[2] = 0;
    msg.words[3] = c->owner_gen;
    msg.cap_fd = c->shm_fd;
    msg.cap_rights = ACCESS_READ | ACCESS_WRITE;

    if (ipc_call_v2(c->ep, &msg) < 0)
        return -1;

    const int64_t st = (int64_t)msg.words[0];
    if (st < 0)
    {
        errno = (int)(-st);
        return -1;
    }

    uint32_t got = (uint32_t)msg.words[1];
    if (got > want)
        got = want;
    if (got > 0 && out)
        memcpy(out, c->shm_buf, (size_t)got * sizeof(mupix_usb_dev_info_t));
    c->attached_count = got;
    return (int)got;
}

int usb_client_rescan(usb_client_t *c)
{
    if (!c || c->ep < 0)
    {
        errno = EINVAL;
        return -1;
    }

    mupix_ipc_msg_t msg;
    ipc_msg_init(&msg, USB_V2_IPC_PROTO);
    msg.words[0] = usb_v2_pack_req0(USB_V2_OP_RESCAN, 0, 0, 0);
    msg.words[3] = c->owner_gen;

    if (ipc_call_v2(c->ep, &msg) < 0)
        return -1;

    const int64_t st = (int64_t)msg.words[0];
    if (st < 0)
    {
        errno = (int)(-st);
        return -1;
    }
    c->attached_count = (uint32_t)msg.words[1];
    return (int)c->attached_count;
}

int usb_client_control_xfer(usb_client_t *c, uint8_t slot_id,
                            const usb_setup_packet_t *setup,
                            void *data, uint32_t len)
{
    if (!c || c->ep < 0 || !setup || slot_id == 0)
    {
        errno = EINVAL;
        return -1;
    }
    if (len > c->shm_size || (len > 0 && !data))
    {
        errno = ERANGE;
        return -1;
    }

    const int is_in = (setup->bmRequestType & USB_REQ_DIR_IN) != 0;
    if (len > 0 && !is_in)
        memcpy(c->shm_buf, data, len);

    mupix_ipc_msg_t msg;
    ipc_msg_init(&msg, USB_V2_IPC_PROTO);
    msg.words[0] = usb_v2_pack_req0(USB_V2_OP_CONTROL_XFER, slot_id, 0, 0);
    msg.words[1] = usb_setup_to_u64(setup);
    msg.words[2] = 0;
    msg.words[3] = c->owner_gen;
    if (len > 0)
    {
        msg.cap_fd = c->shm_fd;
        msg.cap_rights = is_in ? (ACCESS_READ | ACCESS_WRITE) : ACCESS_READ;
    }

    if (ipc_call_v2(c->ep, &msg) < 0)
        return -1;

    const int64_t st = (int64_t)msg.words[0];
    if (st < 0)
    {
        errno = (int)(-st);
        return -1;
    }

    uint32_t xferred = (uint32_t)msg.words[1];
    if (xferred > len)
        xferred = len;
    if (xferred > 0 && is_in)
        memcpy(data, c->shm_buf, xferred);
    return (int)xferred;
}

int usb_client_ep_xfer_poll(usb_client_t *c, uint8_t slot_id, uint8_t ep_addr,
                            void *data, uint32_t len, uint16_t poll_ms_hint)
{
    if (!c || c->ep < 0 || slot_id == 0 || (ep_addr & 0x0Fu) == 0 ||
        (len > 0 && !data))
    {
        errno = EINVAL;
        return -1;
    }
    if (len > c->shm_size)
    {
        errno = ERANGE;
        return -1;
    }

    const int is_in = (ep_addr & 0x80u) != 0;
    if (len > 0 && !is_in)
        memcpy(c->shm_buf, data, len);

    mupix_ipc_msg_t msg;
    ipc_msg_init(&msg, USB_V2_IPC_PROTO);
    msg.words[0] = usb_v2_pack_req0(USB_V2_OP_EP_XFER, slot_id, ep_addr,
                                    poll_ms_hint);
    msg.words[1] = len;
    msg.words[2] = 0;
    msg.words[3] = c->owner_gen;
    if (len > 0)
    {
        msg.cap_fd = c->shm_fd;
        msg.cap_rights = is_in ? (ACCESS_READ | ACCESS_WRITE) : ACCESS_READ;
    }

    if (ipc_call_v2(c->ep, &msg) < 0)
        return -1;

    const int64_t st = (int64_t)msg.words[0];
    if (st < 0)
    {
        errno = (int)(-st);
        return -1;
    }

    uint32_t xferred = (uint32_t)msg.words[1];
    if (xferred > len)
        xferred = len;
    if (xferred > 0 && is_in)
        memcpy(data, c->shm_buf, xferred);
    return (int)xferred;
}

int usb_client_ep_xfer(usb_client_t *c, uint8_t slot_id, uint8_t ep_addr,
                       void *data, uint32_t len)
{
    return usb_client_ep_xfer_poll(c, slot_id, ep_addr, data, len, 0);
}

int usb_client_reset_ep(usb_client_t *c, uint8_t slot_id, uint8_t ep_addr)
{
    if (!c || c->ep < 0 || slot_id == 0 || (ep_addr & 0x0Fu) == 0)
    {
        errno = EINVAL;
        return -1;
    }

    mupix_ipc_msg_t msg;
    ipc_msg_init(&msg, USB_V2_IPC_PROTO);
    msg.words[0] = usb_v2_pack_req0(USB_V2_OP_RESET_EP, slot_id, ep_addr, 0);
    msg.words[3] = c->owner_gen;

    if (ipc_call_v2(c->ep, &msg) < 0)
        return -1;

    const int64_t st = (int64_t)msg.words[0];
    if (st < 0)
    {
        errno = (int)(-st);
        return -1;
    }
    return 0;
}

#endif /* USB_CORE_HOST_PURE */
