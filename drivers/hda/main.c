// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * drivers/hda/main.c - Standalone modular Intel HD Audio (HDA) userspace
 * audio driver (MUPIX 0.8-D).
 *
 * Publishes /services/audio.<dev_name> (AUDIO_V2_IPC_PROTO), reports ready
 * to /services/drvmgr, accepts 48 kHz 16-bit stereo PCM over SHM capabilities,
 * and stops streams & quiesces DMA cleanly on graceful stop.
 */
#include "hda_core.h"

#include <audio_ipc.h>
#include <errno.h>
#include <ipc.h>
#include <mupix_driver.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define HDA_CLIENT_WINDOW_SIZE (64u * 1024u)
#define HDA_RECV_SLICE_NS      (50ULL * 1000000ULL)

static void build_service_name(char *dst, size_t cap, const char *dev_name)
{
    static const char prefix[] = AUDIO_V2_SVC_PREFIX;
    size_t pos = 0;
    for (size_t i = 0; prefix[i] && pos + 1 < cap; i++)
        dst[pos++] = prefix[i];
    for (size_t i = 0; dev_name && dev_name[i] && pos + 1 < cap; i++)
        dst[pos++] = dev_name[i];
    dst[pos] = '\0';
}

static void *reserve_client_window(void)
{
    void *hint = mmap(0, HDA_CLIENT_WINDOW_SIZE, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (hint == MAP_FAILED)
        return 0;
    if (munmap(hint, HDA_CLIENT_WINDOW_SIZE) < 0)
        return 0;
    return hint;
}

static void handle_request(hda_dev_t *hdev, const mupix_drv_ctx_t *sdk,
                           void *client_window, const mupix_ipc_msg_t *req)
{
    mupix_ipc_msg_t rep;
    ipc_msg_init(&rep, AUDIO_V2_IPC_PROTO);

    if (req->proto != AUDIO_V2_IPC_PROTO)
    {
        rep.words[0] = (uint64_t)(int64_t)(-EINVAL);
        if (req->cap_fd >= 0)
            close(req->cap_fd);
        (void)ipc_reply_v2(&rep);
        return;
    }

    const uint32_t op = audio_v2_req_op(req->words[0]);
    const uint32_t arg = audio_v2_req_arg(req->words[0]);
    const uint32_t exp_owner = (uint32_t)req->words[3];

    if (exp_owner != 0 && exp_owner != sdk->owner_gen)
    {
        rep.words[0] = (uint64_t)(int64_t)(-ENODEV);
        if (req->cap_fd >= 0)
            close(req->cap_fd);
        (void)ipc_reply_v2(&rep);
        return;
    }

    switch (op)
    {
    case AUDIO_V2_OP_QUERY:
    {
        uint32_t flags = 0;
        if (hdev->running)
            flags |= AUDIO_V2_FLAG_RUNNING;
        if (hdev->volume == 0)
            flags |= AUDIO_V2_FLAG_MUTED;
        rep.words[0] = 0;
        rep.words[1] = audio_v2_pack_format(AUDIO_V2_SAMPLE_RATE,
                                            AUDIO_V2_CHANNELS,
                                            AUDIO_V2_BITS);
        rep.words[2] = audio_v2_pack_state(hdev->codec_addr, hdev->dac_nid,
                                           hdev->pin_nid, hdev->volume, flags);
        rep.words[3] = audio_v2_pack_identity(sdk->dev_id, sdk->dev_gen,
                                              sdk->owner_gen);
        break;
    }
    case AUDIO_V2_OP_WRITE_PCM:
    {
        const uint64_t offset = req->words[1];
        int rc = 0;
        if (req->cap_fd < 0)
            rc = -EINVAL;
        else if (arg > AUDIO_V2_MAX_WRITE)
            rc = -ERANGE;
        else
        {
            const int cap_sz = shm_size(req->cap_fd);
            if (cap_sz < 0)
                rc = -EINVAL;
            else
            {
                const uint64_t obj_sz = (uint64_t)(uint32_t)cap_sz;
                if (offset > obj_sz || (uint64_t)arg > obj_sz - offset ||
                    offset + (uint64_t)arg > HDA_CLIENT_WINDOW_SIZE)
                    rc = -ERANGE;
            }
        }
        if (rc == 0 && !client_window)
            rc = -ENOMEM;
        if (rc == 0)
        {
            if (shm_map(req->cap_fd, client_window, 0u) < 0)
            {
                rc = errno ? -errno : -EACCES;
            }
            else
            {
                const uint8_t *buf = (const uint8_t *)client_window + (size_t)offset;
                rc = hda_write_pcm(hdev, buf, arg);
                (void)shm_unmap(client_window);
            }
        }
        rep.words[0] = (uint64_t)(int64_t)rc;
        rep.words[1] = rc == 0 ? (uint64_t)arg : 0u;
        rep.words[2] = sdk->owner_gen;
        break;
    }
    case AUDIO_V2_OP_SET_VOL:
    {
        const uint8_t vol = arg > 100u ? 100u : (uint8_t)arg;
        const int rc = hda_set_volume(hdev, vol);
        rep.words[0] = (uint64_t)(int64_t)rc;
        rep.words[1] = hdev->volume;
        rep.words[2] = sdk->owner_gen;
        break;
    }
    case AUDIO_V2_OP_STOP:
    {
        const int rc = hda_stop_stream(hdev);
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

int main(int argc, char **argv)
{
    mupix_drv_ctx_t sdk;
    hda_dev_t hdev;
    char svc_name[64];

    if (mupix_drv_init(&sdk, argc, argv) < 0)
        return 1;

    const int init_rc = hda_init(&hdev, &sdk);
    if (init_rc < 0)
    {
        printf("drv_hda: /devices/%s init failed (err %d)\n",
               sdk.info.name, init_rc);
        (void)mupix_drv_report_failed(&sdk, -init_rc);
        mupix_drv_shutdown(&sdk, hdev.dma_quiesced_ok);
        return 1;
    }

    void *client_window = reserve_client_window();
    int ep = endpoint_create();
    if (ep < 0)
    {
        hda_shutdown(&hdev);
        (void)mupix_drv_report_failed(&sdk, errno ? errno : ENOMEM);
        mupix_drv_shutdown(&sdk, hdev.dma_quiesced_ok);
        return 1;
    }

    build_service_name(svc_name, sizeof(svc_name), sdk.info.name);
    uint32_t registration = 0;
    if (service_publish(ep, svc_name, 1, &registration) < 0 || mupix_drv_report_ready(&sdk) < 0)
    {
        (void)service_unpublish(svc_name, registration);
        close(ep);
        hda_shutdown(&hdev);
        (void)mupix_drv_report_failed(&sdk, errno ? errno : EIO);
        mupix_drv_shutdown(&sdk, hdev.dma_quiesced_ok);
        return 1;
    }

    printf("drv_hda: /devices/%s codec %u (afg %u dac %u pin %u) -> /services/%s\n",
           sdk.info.name, (unsigned)hdev.codec_addr, (unsigned)hdev.afg_nid,
           (unsigned)hdev.dac_nid, (unsigned)hdev.pin_nid, svc_name);

    for (;;)
    {
        if (mupix_drv_should_stop(&sdk))
            break;
        mupix_ipc_msg_t req;
        ipc_msg_init(&req, 0);
        req.deadline_ns = HDA_RECV_SLICE_NS;
        errno = 0;
        if (ipc_recv_v2(ep, &req) == 0)
        {
            handle_request(&hdev, &sdk, client_window, &req);
            if (hdev.faulted)
                break;
            continue;
        }
        if (errno == ETIMEDOUT || errno == EAGAIN || errno == EINTR)
        {
            if (!mupix_drv_is_alive(&sdk))
                break;
            continue;
        }
        break;
    }

    (void)service_unpublish(svc_name, registration);
    close(ep);
    hda_shutdown(&hdev);
    mupix_drv_shutdown(&sdk, hdev.dma_quiesced_ok);
    return hdev.faulted ? 1 : 0;
}
