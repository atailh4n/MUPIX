// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/lsusb/lsusb.c - List USB host controllers and attached USB devices
 * over IPC v2 (/services/usb.<dev>, MUPIX 0.8-B).
 *
 * Usage:
 *   lsusb      List all active USB controllers and attached devices
 *   lsusb -r   Rescan root hub ports on every active controller, then list
 */
#include <device.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <usb_core.h>

static void build_usb_svc(char *dst, size_t cap, const char *dev_name)
{
    static const char prefix[] = USB_V2_SVC_PREFIX;
    size_t pos = 0;

    for (size_t i = 0; prefix[i] && pos + 1 < cap; i++)
        dst[pos++] = prefix[i];
    for (size_t i = 0; dev_name && dev_name[i] && pos + 1 < cap; i++)
        dst[pos++] = dev_name[i];
    dst[pos] = '\0';
}

static const char *ep_type_short(uint8_t attr)
{
    switch (attr & 0x03u)
    {
    case USB_EP_TYPE_ISOCH: return "ISO";
    case USB_EP_TYPE_BULK:  return "BULK";
    case USB_EP_TYPE_INTR:  return "INTR";
    default:                return "CTRL";
    }
}

int main(int argc, char **argv)
{
    int do_rescan = 0;

    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "-r") == 0 || strcmp(argv[i], "--rescan") == 0)
            do_rescan = 1;
        else
        {
            printf("usage: lsusb [-r|--rescan]\n");
            return 1;
        }
    }

    static mupix_device_info_t devs[DEVICE_MAX];
    const int n = device_list(devs, DEVICE_MAX, NULL);
    if (n < 0)
    {
        printf("lsusb: device_list failed (errno %d)\n", errno);
        return 1;
    }

    int found_ctrl = 0;
    for (int i = 0; i < n; i++)
    {
        if (devs[i].kind != DEVICE_KIND_USB)
            continue;

        char svc[64];
        build_usb_svc(svc, sizeof(svc), devs[i].name);

        usb_client_t cli;
        if (usb_client_open(&cli, svc) < 0)
        {
            printf("Controller /devices/%s (service /services/%s unavailable, errno %d)\n",
                   devs[i].name, svc, errno);
            found_ctrl++;
            continue;
        }

        found_ctrl++;
        if (do_rescan)
            (void)usb_client_rescan(&cli);

        printf("Controller /services/%s: xHCI %u.%02x, %u ports, %u slots, %uB ctx\n",
               svc, (unsigned)(cli.hci_version >> 8),
               (unsigned)(cli.hci_version & 0xFFu),
               (unsigned)cli.max_ports, (unsigned)cli.max_slots,
               (unsigned)cli.ctx_size);

        static mupix_usb_dev_info_t udevs[16];
        const int ucnt = usb_client_list_devs(&cli, udevs, 16u);
        if (ucnt <= 0)
        {
            printf("  (no USB devices attached)\n");
        }
        else
        {
            for (int u = 0; u < ucnt; u++)
            {
                const mupix_usb_dev_info_t *d = &udevs[u];
                const uint8_t cls = d->dev_class ? d->dev_class : d->iface_class;
                const uint8_t sub = d->dev_class ? d->dev_subclass : d->iface_subclass;
                const uint8_t pro = d->dev_class ? d->dev_protocol : d->iface_protocol;

                printf("  Port %02u Slot %02u [%s] %04x:%04x %s (%02x:%02x:%02x)",
                       (unsigned)d->port, (unsigned)d->slot_id,
                       usb_speed_name(d->speed),
                       (unsigned)d->vendor_id, (unsigned)d->product_id,
                       usb_class_name(cls, sub, pro),
                       (unsigned)cls, (unsigned)sub, (unsigned)pro);
                if (d->manufacturer[0] || d->product[0])
                {
                    printf(" \"%s%s%s\"",
                           d->manufacturer,
                           (d->manufacturer[0] && d->product[0]) ? " " : "",
                           d->product);
                }
                printf("\n");

                for (uint8_t e = 0; e < d->num_endpoints; e++)
                {
                    const mupix_usb_ep_info_t *ep = &d->endpoints[e];
                    printf("    EP 0x%02x (DCI %u) %s %s mps=%u int=%u\n",
                           (unsigned)ep->addr, (unsigned)ep->dci,
                           ep_type_short(ep->attr),
                           (ep->addr & 0x80u) ? "IN" : "OUT",
                           (unsigned)ep->max_packet, (unsigned)ep->interval);
                }
            }
        }

        usb_client_close(&cli);
    }

    if (!found_ctrl)
        printf("lsusb: no USB host controllers found\n");
    return 0;
}
