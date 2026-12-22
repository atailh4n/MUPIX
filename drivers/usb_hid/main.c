// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * drivers/usb_hid/main.c - Standalone USB HID Keyboard & Mouse class driver
 * (MUPIX 0.8-C).
 *
 * Connects to an active xHCI USB host controller (/services/usb.<dev>) over
 * IPC v2, discovers all attached HID Boot Keyboards (03:01:01) and Boot Mice
 * (03:01:02), configures Boot Protocol, polls Interrupt IN endpoints without
 * stalling the controller, and injects canonical 32-byte mupix_input_event_t
 * events into /services/input (consrv) so US / Turkish Q (trq) / German (de)
 * keyboard layouts and pointer consumers work identically across PS/2, VirtIO,
 * and USB HID.
 *
 * Usage: drv_usb_hid [usb.<dev_name>]
 */
#include "usb_hid_core.h"

#include <device.h>
#include <errno.h>
#include <input.h>
#include <ipc.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <usb_core.h>

#define HID_MAX_DEVS 8u

static int ipc_ctrl_xfer(void *ctx, uint8_t slot_id,
                         const usb_setup_packet_t *setup,
                         void *data, uint32_t len)
{
    const int rc = usb_client_control_xfer((usb_client_t *)ctx, slot_id,
                                           setup, data, len);
    return rc < 0 ? (errno ? -errno : -EIO) : rc;
}

static int ipc_intr_in(void *ctx, uint8_t slot_id, uint8_t ep_addr,
                       void *data, uint32_t len, uint16_t poll_ms)
{
    const int rc = usb_client_ep_xfer_poll((usb_client_t *)ctx, slot_id,
                                           ep_addr, data, len, poll_ms);
    return rc < 0 ? (errno ? -errno : -EIO) : rc;
}

static int ipc_reset_ep(void *ctx, uint8_t slot_id, uint8_t ep_addr)
{
    const int rc = usb_client_reset_ep((usb_client_t *)ctx, slot_id, ep_addr);
    return rc < 0 ? (errno ? -errno : -EIO) : 0;
}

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

static void copy_str(char *dst, size_t cap, const char *src)
{
    size_t i = 0;
    if (!dst || cap == 0)
        return;
    for (; src && src[i] && i + 1 < cap; i++)
        dst[i] = src[i];
    dst[i] = '\0';
}

static int open_first_usb_controller(usb_client_t *cli, const char *explicit_svc,
                                     char svc_out[64])
{
    if (explicit_svc && explicit_svc[0])
    {
        copy_str(svc_out, 64, explicit_svc);
        return usb_client_open(cli, svc_out);
    }

    static mupix_device_info_t devs[DEVICE_MAX];
    const int n = device_list(devs, DEVICE_MAX, NULL);
    for (int i = 0; i < n; i++)
    {
        if (devs[i].kind != DEVICE_KIND_USB)
            continue;
        build_usb_svc(svc_out, 64, devs[i].name);
        if (usb_client_open(cli, svc_out) == 0)
            return 0;
    }
    return -1;
}

static void inject_to_consrv(int input_ep, const mupix_input_event_t *evs, int n)
{
    if (input_ep < 0 || !evs || n <= 0)
        return;

    for (int i = 0; i < n; i++)
    {
        mupix_ipc_msg_t msg;
        ipc_msg_init(&msg, INPUT_IPC_PROTO);
        msg.words[0] = INPUT_OP_INJECT_EVENT;
        msg.words[1] = input_pack_event_meta(evs[i].type, evs[i].code,
                                             evs[i].modifiers, evs[i].device_id);
        msg.words[2] = (uint64_t)(int64_t)evs[i].value;
        (void)ipc_call_v2(input_ep, &msg);
    }
}

int main(int argc, char **argv)
{
    const char *explicit_svc = (argc >= 2) ? argv[1] : NULL;
    char svc_name[64];
    usb_client_t cli;

    if (open_first_usb_controller(&cli, explicit_svc, svc_name) < 0)
    {
        printf("drv_usb_hid: no active USB host controller found\n");
        return 1;
    }

    static mupix_usb_dev_info_t udevs[16];
    const int ucnt = usb_client_list_devs(&cli, udevs, 16u);

    const usb_hid_transport_t tr = {
        .control_xfer = ipc_ctrl_xfer,
        .intr_in      = ipc_intr_in,
        .reset_ep     = ipc_reset_ep,
    };

    usb_hid_kbd_t kbds[HID_MAX_DEVS];
    usb_hid_mouse_t mice[HID_MAX_DEVS];
    uint32_t kbd_cnt = 0, mouse_cnt = 0;

    for (int i = 0; i < ucnt; i++)
    {
        uint8_t ep_in = 0;
        uint16_t mps = 0;
        if (kbd_cnt < HID_MAX_DEVS &&
            usb_hid_is_boot_kbd(&udevs[i], &ep_in, &mps))
        {
            (void)usb_hid_configure_boot(&tr, &cli, (uint8_t)udevs[i].slot_id,
                                         udevs[i].iface_number);
            usb_hid_kbd_init(&kbds[kbd_cnt++], (uint8_t)udevs[i].slot_id,
                             udevs[i].iface_number, ep_in, mps);
            printf("drv_usb_hid: bound keyboard slot=%u ep=0x%02x (%s)\n",
                   (unsigned)udevs[i].slot_id, (unsigned)ep_in,
                   udevs[i].product[0] ? udevs[i].product : "USB Keyboard");
        }
        else if (mouse_cnt < HID_MAX_DEVS &&
                 usb_hid_is_boot_mouse(&udevs[i], &ep_in, &mps))
        {
            (void)usb_hid_configure_boot(&tr, &cli, (uint8_t)udevs[i].slot_id,
                                         udevs[i].iface_number);
            usb_hid_mouse_init(&mice[mouse_cnt++], (uint8_t)udevs[i].slot_id,
                               udevs[i].iface_number, ep_in, mps);
            printf("drv_usb_hid: bound mouse slot=%u ep=0x%02x (%s)\n",
                   (unsigned)udevs[i].slot_id, (unsigned)ep_in,
                   udevs[i].product[0] ? udevs[i].product : "USB Mouse");
        }
    }

    if (kbd_cnt == 0 && mouse_cnt == 0)
    {
        printf("drv_usb_hid: no USB HID keyboard/mouse attached on /services/%s\n",
               svc_name);
        usb_client_close(&cli);
        return 0;
    }

    int input_ep = service_open(INPUT_SERVICE_NAME, ACCESS_IPC_CALL);
    if (input_ep < 0)
        printf("drv_usb_hid: /services/input unavailable (errno %d), polling anyway\n",
               errno);

    for (;;)
    {
        mupix_input_event_t evs[USB_HID_MAX_EVENTS];
        int any_err = 0;

        for (uint32_t i = 0; i < kbd_cnt; i++)
        {
            const int n = usb_hid_kbd_poll(&kbds[i], &tr, &cli, 4u,
                                           evs, USB_HID_MAX_EVENTS);
            if (n > 0)
                inject_to_consrv(input_ep, evs, n);
            else if (n == -ENODEV || n == -EPIPE)
                any_err = 1;
        }

        for (uint32_t i = 0; i < mouse_cnt; i++)
        {
            const int n = usb_hid_mouse_poll(&mice[i], &tr, &cli, 4u,
                                             evs, USB_HID_MAX_EVENTS);
            if (n > 0)
                inject_to_consrv(input_ep, evs, n);
            else if (n == -ENODEV || n == -EPIPE)
                any_err = 1;
        }

        if (any_err)
            break;
        sleep(1);
    }

    if (input_ep >= 0)
        close(input_ep);
    usb_client_close(&cli);
    return 0;
}
