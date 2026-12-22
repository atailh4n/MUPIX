// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * drivers/xhci/main.c - Standalone modular xHCI USB 3.x userspace driver
 * (MUPIX 0.8-B).
 *
 * Launched by drvmgr via PID 1 (SVC_OP_SPAWN_DRV):
 *   argv[1] = restricted exclusive claim capability fd (READ | WRITE)
 *   argv[2] = dev_id
 *   argv[3] = dev_gen
 *   argv[4] = owner_gen
 *   argv[5] = optional non-blocking graceful-stop pipe fd
 *
 * Publishes its IPC v2 USB host-controller endpoint at /services/usb.<dev_name>
 * (USB_V2_IPC_PROTO), reports bind readiness to /services/drvmgr, and serves
 * enumeration, root-hub rescan, Control/Bulk/Interrupt transfers, and endpoint
 * stall recovery until gracefully stopped, revoked, or faulted.
 */
#include "xhci_core.h"

#include <errno.h>
#include <ipc.h>
#include <mupix_driver.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <usb_core.h>

#define XHCI_CLIENT_WINDOW_SIZE (1024u * 1024u) /* SHM_MAX_SIZE */
#define XHCI_RECV_SLICE_NS      (50ULL * 1000000ULL)

static void build_service_name(char *dst, size_t cap, const char *dev_name)
{
    static const char prefix[] = USB_V2_SVC_PREFIX;
    size_t pos = 0;

    if (!dst || cap == 0)
        return;
    for (size_t i = 0; prefix[i] && pos + 1 < cap; i++)
        dst[pos++] = prefix[i];
    if (dev_name)
    {
        for (size_t i = 0; dev_name[i] && pos + 1 < cap; i++)
            dst[pos++] = dev_name[i];
    }
    dst[pos] = '\0';
}

static void *reserve_client_window(void)
{
    void *hint = mmap(0, XHCI_CLIENT_WINDOW_SIZE, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (hint == MAP_FAILED)
        return 0;
    if (munmap(hint, XHCI_CLIENT_WINDOW_SIZE) < 0)
        return 0;
    return hint;
}

static int validate_shm_slice(int cap_fd, uint64_t offset, uint64_t len)
{
    if (cap_fd < 0)
        return -EINVAL;
    const int sz = shm_size(cap_fd);
    if (sz < 0)
        return -EINVAL;
    const uint64_t obj_sz = (uint64_t)(uint32_t)sz;
    if (offset > obj_sz || len > obj_sz - offset)
        return -ERANGE;
    return 0;
}

static void handle_request(xhci_dev_t *xdev, const mupix_drv_ctx_t *sdk,
                           void *client_window, const mupix_ipc_msg_t *req)
{
    mupix_ipc_msg_t rep;
    ipc_msg_init(&rep, USB_V2_IPC_PROTO);

    if (req->proto != USB_V2_IPC_PROTO)
    {
        rep.words[0] = (uint64_t)(int64_t)(-EINVAL);
        if (req->cap_fd >= 0)
            close(req->cap_fd);
        (void)ipc_reply_v2(&rep);
        return;
    }

    const uint32_t op        = usb_v2_req_op(req->words[0]);
    const uint8_t  slot_id   = usb_v2_req_slot(req->words[0]);
    const uint8_t  ep_addr   = usb_v2_req_ep(req->words[0]);
    const uint32_t exp_owner = (uint32_t)req->words[3];

    if (op != USB_V2_OP_CTRL_INFO && exp_owner != 0 && exp_owner != sdk->owner_gen)
    {
        rep.words[0] = (uint64_t)(int64_t)(-ENODEV);
        if (req->cap_fd >= 0)
            close(req->cap_fd);
        (void)ipc_reply_v2(&rep);
        return;
    }

    switch (op)
    {
    case USB_V2_OP_CTRL_INFO:
        rep.words[0] = 0;
        rep.words[1] = (uint64_t)(xdev->max_ports & 0xFFFFu) |
                       ((uint64_t)(xdev->max_slots & 0xFFFFu) << 16) |
                       ((uint64_t)xdev->hci_version << 32);
        rep.words[2] = (uint64_t)(xdev->attached_count & 0xFFFFu) |
                       ((uint64_t)(xdev->ctx_size & 0xFFFFu) << 16);
        rep.words[3] = usb_v2_pack_identity(sdk->dev_id, sdk->dev_gen,
                                            sdk->owner_gen);
        break;

    case USB_V2_OP_LIST_DEVS:
    {
        uint32_t want = (uint32_t)req->words[1];
        const uint64_t offset = req->words[2];
        if (want > XHCI_MAX_SLOTS)
            want = XHCI_MAX_SLOTS;

        if (want == 0)
        {
            rep.words[0] = 0;
            rep.words[1] = 0;
            rep.words[2] = sdk->owner_gen;
            break;
        }

        const uint64_t need = (uint64_t)want * sizeof(mupix_usb_dev_info_t);
        int rc = validate_shm_slice(req->cap_fd, offset, need);
        if (rc == 0 && !client_window)
            rc = -ENOMEM;
        if (rc == 0 && shm_map(req->cap_fd, client_window, SHM_WRITABLE) < 0)
            rc = errno ? -errno : -EACCES;

        if (rc == 0)
        {
            mupix_usb_dev_info_t *dst =
                (mupix_usb_dev_info_t *)((uint8_t *)client_window + (size_t)offset);
            const int cnt = xhci_list_devices(xdev, dst, want);
            (void)shm_unmap(client_window);
            if (cnt < 0)
                rc = cnt;
            else
                rep.words[1] = (uint64_t)(uint32_t)cnt;
        }
        rep.words[0] = (uint64_t)(int64_t)rc;
        rep.words[2] = sdk->owner_gen;
        break;
    }

    case USB_V2_OP_RESCAN:
    {
        const int cnt = xhci_rescan_ports(xdev);
        rep.words[0] = (uint64_t)(int64_t)(cnt < 0 ? cnt : 0);
        rep.words[1] = cnt < 0 ? 0 : (uint64_t)(uint32_t)cnt;
        rep.words[2] = sdk->owner_gen;
        break;
    }

    case USB_V2_OP_CONTROL_XFER:
    {
        usb_setup_packet_t setup;
        usb_u64_to_setup(req->words[1], &setup);
        const uint32_t len = setup.wLength;
        const uint64_t offset = req->words[2];
        const int is_in = (setup.bmRequestType & USB_REQ_DIR_IN) != 0;

        if (len > USB_IPC_MAX_BYTES)
        {
            rep.words[0] = (uint64_t)(int64_t)(-ERANGE);
            break;
        }

        int rc = 0;
        if (len == 0)
        {
            rc = xhci_control_xfer(xdev, slot_id, &setup, NULL, 0);
        }
        else
        {
            rc = validate_shm_slice(req->cap_fd, offset, len);
            if (rc == 0 && !client_window)
                rc = -ENOMEM;
            const uint32_t mflags = is_in ? SHM_WRITABLE : 0u;
            if (rc == 0 && shm_map(req->cap_fd, client_window, mflags) < 0)
                rc = errno ? -errno : -EACCES;
            if (rc == 0)
            {
                uint8_t *buf = (uint8_t *)client_window + (size_t)offset;
                rc = xhci_control_xfer(xdev, slot_id, &setup, buf, len);
                (void)shm_unmap(client_window);
            }
        }
        rep.words[0] = (uint64_t)(int64_t)(rc < 0 ? rc : 0);
        rep.words[1] = rc < 0 ? 0 : (uint64_t)(uint32_t)rc;
        rep.words[2] = sdk->owner_gen;
        break;
    }

    case USB_V2_OP_EP_XFER:
    {
        const uint64_t len64 = req->words[1];
        const uint64_t offset = req->words[2];
        const uint16_t poll_hint = usb_v2_req_aux(req->words[0]);
        const uint32_t poll_iters = poll_hint ? ((uint32_t)poll_hint * 1000u) : 0u;
        const int is_in = (ep_addr & 0x80u) != 0;

        if (len64 > USB_IPC_MAX_BYTES)
        {
            rep.words[0] = (uint64_t)(int64_t)(-ERANGE);
            break;
        }
        const uint32_t len = (uint32_t)len64;

        int rc = 0;
        if (len == 0)
        {
            rc = xhci_ep_xfer_poll(xdev, slot_id, ep_addr, NULL, 0, poll_iters);
        }
        else
        {
            rc = validate_shm_slice(req->cap_fd, offset, len);
            if (rc == 0 && !client_window)
                rc = -ENOMEM;
            const uint32_t mflags = is_in ? SHM_WRITABLE : 0u;
            if (rc == 0 && shm_map(req->cap_fd, client_window, mflags) < 0)
                rc = errno ? -errno : -EACCES;
            if (rc == 0)
            {
                uint8_t *buf = (uint8_t *)client_window + (size_t)offset;
                rc = xhci_ep_xfer_poll(xdev, slot_id, ep_addr, buf, len, poll_iters);
                (void)shm_unmap(client_window);
            }
        }
        rep.words[0] = (uint64_t)(int64_t)(rc < 0 ? rc : 0);
        rep.words[1] = rc < 0 ? 0 : (uint64_t)(uint32_t)rc;
        rep.words[2] = sdk->owner_gen;
        break;
    }

    case USB_V2_OP_RESET_EP:
    {
        const int rc = xhci_reset_endpoint(xdev, slot_id, ep_addr);
        rep.words[0] = (uint64_t)(int64_t)rc;
        rep.words[2] = sdk->owner_gen;
        break;
    }

    default:
        rep.words[0] = (uint64_t)(int64_t)(-ENOSYS);
        break;
    }

    if (req->cap_fd >= 0)
        close(req->cap_fd);
    (void)ipc_reply_v2(&rep);
}

static int run_controller(int argc, char **argv, xhci_dev_t *xdev)
{
    mupix_drv_ctx_t sdk;
    char svc_name[64];
    void *client_window = 0;
    int ep = -1;

    if (mupix_drv_init(&sdk, argc, argv) < 0)
    {
        printf("drv_xhci: SDK init failed (errno %d)\n", errno);
        return 1;
    }

    const int init_rc = xhci_init(xdev, &sdk);
    if (init_rc < 0)
    {
        printf("drv_xhci: /devices/%s init failed (err %d)\n",
               sdk.info.name, init_rc);
        (void)mupix_drv_report_failed(&sdk, -init_rc);
        mupix_drv_shutdown(&sdk, xdev->dma_quiesced_ok);
        return 1;
    }

    client_window = reserve_client_window();
    ep = endpoint_create();
    if (ep < 0)
    {
        const int err = errno ? errno : ENOMEM;
        xhci_shutdown(xdev);
        (void)mupix_drv_report_failed(&sdk, err);
        mupix_drv_shutdown(&sdk, xdev->dma_quiesced_ok);
        return 1;
    }

    build_service_name(svc_name, sizeof(svc_name), sdk.info.name);
    uint32_t registration = 0;
    if (service_publish(ep, svc_name, 1, &registration) < 0)
    {
        const int err = errno ? errno : EEXIST;
        printf("drv_xhci: cannot publish /services/%s (errno %d)\n",
               svc_name, err);
        close(ep);
        xhci_shutdown(xdev);
        (void)mupix_drv_report_failed(&sdk, err);
        mupix_drv_shutdown(&sdk, xdev->dma_quiesced_ok);
        return 1;
    }

    if (mupix_drv_report_ready(&sdk) < 0)
    {
        (void)service_unpublish(svc_name, registration);
        close(ep);
        xhci_shutdown(xdev);
        mupix_drv_shutdown(&sdk, xdev->dma_quiesced_ok);
        return 1;
    }

    printf("drv_xhci: /devices/%s (xHCI %u.%02x, %u ports, %uB ctx) -> /services/%s (%u usb dev)\n",
           sdk.info.name, (unsigned)(xdev->hci_version >> 8),
           (unsigned)(xdev->hci_version & 0xFFu),
           (unsigned)xdev->max_ports, (unsigned)xdev->ctx_size,
           svc_name, (unsigned)xdev->attached_count);

    for (;;)
    {
        if (mupix_drv_should_stop(&sdk))
            break;

        mupix_ipc_msg_t req;
        ipc_msg_init(&req, 0);
        req.deadline_ns = XHCI_RECV_SLICE_NS;

        errno = 0;
        const int rc = ipc_recv_v2(ep, &req);
        if (rc == 0)
        {
            handle_request(xdev, &sdk, client_window, &req);
            if (xdev->faulted)
                break;
            continue;
        }
        if (errno == ETIMEDOUT || errno == EAGAIN || errno == EINTR)
        {
            if (!mupix_drv_is_alive(&sdk))
                break;
            if (xdev->port_change_pending)
                (void)xhci_rescan_ports(xdev);
            continue;
        }
        break;
    }

    (void)service_unpublish(svc_name, registration);
    close(ep);
    xhci_shutdown(xdev);
    mupix_drv_shutdown(&sdk, xdev->dma_quiesced_ok);
    return xdev->faulted ? 1 : 0;
}

/* The slot table alone exceeds the 16 KiB initial stack on i386 and RV64. */
int main(int argc, char **argv)
{
    xhci_dev_t *dev = malloc(sizeof(*dev));
    if (!dev)
        return 1;
    int status = run_controller(argc, argv, dev);
    free(dev);
    return status;
}
