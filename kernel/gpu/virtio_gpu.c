// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/virtio_gpu.h>

#include <arch/memlayout.h>
#include <arch/spinlock.h>
#include <kernel/console.h>
#include <kernel/fb.h>
#include <kernel/fb_console.h>
#include <kernel/pmm.h>

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/*
 * Shared virtio-gpu core (see kernel/virtio_gpu.h).
 *
 * The transport callbacks hide the bus: notify/ack are virtio-pci on both
 * architectures today, and the queue pointer is whatever the transport set
 * up.  Nothing here knows or cares which one it is.
 */

/* ------------------------------------------------------------------ */
/* Control queue commands                                              */
/* ------------------------------------------------------------------ */

#define VIRTIO_GPU_CMD_GET_DISPLAY_INFO        0x0100u
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_2D      0x0101u
#define VIRTIO_GPU_CMD_SET_SCANOUT             0x0103u
#define VIRTIO_GPU_CMD_RESOURCE_FLUSH          0x0104u
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D     0x0105u
#define VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING 0x0106u

#define VIRTIO_GPU_RESP_OK_NODATA       0x1100u
#define VIRTIO_GPU_RESP_OK_DISPLAY_INFO 0x1101u
#define VIRTIO_GPU_RESP_ERR_UNSPEC      0x1200u

/* B8G8R8X8 in memory is xRGB8888 little-endian: the layout the generic fb
 * core describes with red at bit 16, green at 8, blue at 0. */
#define VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM 2u

#define VIRTIO_GPU_MAX_SCANOUTS 16u

typedef struct virtio_gpu_ctrl_hdr
{
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint32_t padding;
} virtio_gpu_ctrl_hdr_t;

typedef struct virtio_gpu_rect
{
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
} virtio_gpu_rect_t;

typedef struct virtio_gpu_resource_create_2d
{
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t resource_id;
    uint32_t format;
    uint32_t width;
    uint32_t height;
} virtio_gpu_resource_create_2d_t;

typedef struct virtio_gpu_mem_entry
{
    uint64_t addr; /* guest-physical */
    uint32_t length;
    uint32_t padding;
} virtio_gpu_mem_entry_t;

typedef struct virtio_gpu_resource_attach_backing
{
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t resource_id;
    uint32_t nr_entries;
    virtio_gpu_mem_entry_t entries[1];
} virtio_gpu_resource_attach_backing_t;

typedef struct virtio_gpu_set_scanout
{
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_rect_t rect;
    uint32_t scanout_id;
    uint32_t resource_id;
} virtio_gpu_set_scanout_t;

typedef struct virtio_gpu_resource_flush
{
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_rect_t rect;
    uint32_t resource_id;
    uint32_t padding;
} virtio_gpu_resource_flush_t;

typedef struct virtio_gpu_transfer_to_host_2d
{
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_rect_t rect;
    uint64_t offset;
    uint32_t resource_id;
    uint32_t padding;
} virtio_gpu_transfer_to_host_2d_t;

typedef struct virtio_gpu_display_one
{
    virtio_gpu_rect_t rect;
    uint32_t enabled;
    uint32_t flags;
} virtio_gpu_display_one_t;

typedef struct virtio_gpu_resp_display_info
{
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_display_one_t display[VIRTIO_GPU_MAX_SCANOUTS];
} virtio_gpu_resp_display_info_t;

/* The wire structures are naturally packed: no compiler padding. */
_Static_assert(sizeof(virtio_gpu_ctrl_hdr_t) == 24, "gpu header layout");
_Static_assert(sizeof(virtio_gpu_resource_create_2d_t) == 40, "create_2d layout");
_Static_assert(sizeof(virtio_gpu_resource_attach_backing_t) == 48,
               "attach_backing layout");
_Static_assert(sizeof(virtio_gpu_set_scanout_t) == 48, "set_scanout layout");
_Static_assert(sizeof(virtio_gpu_resource_flush_t) == 48, "flush layout");
_Static_assert(sizeof(virtio_gpu_transfer_to_host_2d_t) == 56,
               "transfer layout");
_Static_assert(sizeof(virtio_gpu_resp_display_info_t) == 408,
               "display info layout");

/* ------------------------------------------------------------------ */
/* Driver state                                                        */
/* ------------------------------------------------------------------ */

/* Request at the start of the command frame, response in its second half:
 * 2 KiB is more than the largest response (display info, 408 bytes). */
#define GPU_RESP_OFFSET 2048u
#define GPU_RESP_MAX    (PMM_FRAME_SIZE - GPU_RESP_OFFSET)

/* Bounded polling: a wedged device is an error, never a hang. */
#define GPU_POLL_LIMIT 10000000u

#define GPU_RESOURCE_ID 1u
#define GPU_SCANOUT_ID  0u

typedef struct virtio_gpu_dev
{
    virtio_gpu_transport_t tp;
    spinlock_t lock;

    uint8_t *cmd;      /* direct-mapped command frame */
    uint64_t cmd_pa;
    phys_addr_t fb_pa;

    uint32_t width;
    uint32_t height;
    uint32_t pitch;

    uint32_t last_resp; /* response type of the last failed command */
    bool transport_ready;
    bool active;
    bool flush_broken;
} virtio_gpu_dev_t;

static virtio_gpu_dev_t gpu;

/* ------------------------------------------------------------------ */
/* Console helpers                                                    */
/* ------------------------------------------------------------------ */

/* Print the low @digits hex digits of @value (4, 8, ...): the PCI ids,
 * addresses and response codes this driver reports.  console_put_hex()
 * pads to sizeof(uintptr_t), which is 16 digits on riscv64. */
static void put_hex(uint64_t value, uint32_t digits)
{
    static const char hex[] = "0123456789abcdef";

    for (uint32_t i = digits; i > 0; i--)
        console_putc(hex[(value >> ((i - 1) * 4)) & 0xfu]);
}

/* ------------------------------------------------------------------ */
/* Control queue                                                       */
/* ------------------------------------------------------------------ */

static virtio_gpu_ctrl_hdr_t *cmd_header(uint32_t type)
{
    virtio_gpu_ctrl_hdr_t *hdr = (virtio_gpu_ctrl_hdr_t *)gpu.cmd;

    memset(hdr, 0, sizeof(*hdr));
    hdr->type = type;
    return hdr;
}

/* Bounded wait for the device to consume the chain head 0. */
static int gpu_wait_used(uint32_t *id_out, uint32_t *len_out)
{
    for (uint32_t i = 0; i < GPU_POLL_LIMIT; i++)
    {
        if (virtio_queue_pop_used(gpu.tp.queue, id_out, len_out))
        {
            if (gpu.tp.ack)
                gpu.tp.ack(gpu.tp.ctx);
            return 0;
        }
        cpu_relax();
    }

    return -1;
}

/*
 * Send the request built in gpu.cmd and wait for its response.
 * @req_len: bytes of request to make device-readable
 * @expect: response type of a successful command
 *
 * Returns 0 when the device answered with @expect, -1 otherwise (timeout,
 * short used element, or an error response, whose type is kept in
 * gpu.last_resp).
 */
static int gpu_cmd(uint32_t req_len, uint32_t expect)
{
    virtio_queue_t *q = gpu.tp.queue;
    virtio_gpu_ctrl_hdr_t *resp =
        (virtio_gpu_ctrl_hdr_t *)(gpu.cmd + GPU_RESP_OFFSET);
    uint32_t used_id = 0, used_len = 0, resp_type;

    if (!gpu.transport_ready || !q || req_len == 0 || req_len > GPU_RESP_OFFSET)
        return -1;

    /* Poison the response so a device that lies about the used length is
     * caught by the type check below. */
    resp->type = 0xffffffffu;

    q->desc[0].addr = gpu.cmd_pa;
    q->desc[0].len = req_len;
    q->desc[0].flags = VIRTQ_DESC_F_NEXT;
    q->desc[0].next = 1;

    q->desc[1].addr = gpu.cmd_pa + GPU_RESP_OFFSET;
    q->desc[1].len = GPU_RESP_MAX;
    q->desc[1].flags = VIRTQ_DESC_F_WRITE;
    q->desc[1].next = 0;

    virtio_queue_add_avail(q, 0);
    gpu.tp.notify(gpu.tp.ctx, q);

    if (gpu_wait_used(&used_id, &used_len) < 0)
    {
        gpu.last_resp = 0;
        return -1;
    }
    if (used_id != 0 || used_len < sizeof(virtio_gpu_ctrl_hdr_t))
    {
        gpu.last_resp = 0;
        return -1;
    }

    resp_type = *(volatile uint32_t *)&resp->type;
    gpu.last_resp = resp_type;
    return resp_type == expect ? 0 : -1;
}

/* Query the size of scanout 0.  This is the size the user actually sees,
 * so the framebuffer, the 2D resource and the scanout rectangle all use
 * it (clamped by the caller). */
static int gpu_get_display_info(uint32_t *width, uint32_t *height)
{
    virtio_gpu_resp_display_info_t *resp =
        (virtio_gpu_resp_display_info_t *)(gpu.cmd + GPU_RESP_OFFSET);

    (void)cmd_header(VIRTIO_GPU_CMD_GET_DISPLAY_INFO);
    if (gpu_cmd(sizeof(virtio_gpu_ctrl_hdr_t),
                VIRTIO_GPU_RESP_OK_DISPLAY_INFO) != 0)
        return -1;

    *width = resp->display[0].rect.width;
    *height = resp->display[0].rect.height;
    return 0;
}

static int gpu_resource_create_2d(uint32_t resource_id, uint32_t format,
                                 uint32_t width, uint32_t height)
{
    virtio_gpu_resource_create_2d_t *req =
        (virtio_gpu_resource_create_2d_t *)cmd_header(
            VIRTIO_GPU_CMD_RESOURCE_CREATE_2D);

    req->resource_id = resource_id;
    req->format = format;
    req->width = width;
    req->height = height;

    return gpu_cmd(sizeof(*req), VIRTIO_GPU_RESP_OK_NODATA);
}

static int gpu_resource_attach_backing(uint32_t resource_id, uint64_t addr,
                                      uint32_t length)
{
    virtio_gpu_resource_attach_backing_t *req =
        (virtio_gpu_resource_attach_backing_t *)cmd_header(
            VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING);

    req->resource_id = resource_id;
    req->nr_entries = 1;
    req->entries[0].addr = addr;
    req->entries[0].length = length;
    req->entries[0].padding = 0;

    return gpu_cmd(sizeof(*req), VIRTIO_GPU_RESP_OK_NODATA);
}

static int gpu_set_scanout(uint32_t scanout_id, uint32_t resource_id,
                          uint32_t x, uint32_t y, uint32_t width,
                          uint32_t height)
{
    virtio_gpu_set_scanout_t *req =
        (virtio_gpu_set_scanout_t *)cmd_header(VIRTIO_GPU_CMD_SET_SCANOUT);

    req->rect.x = x;
    req->rect.y = y;
    req->rect.width = width;
    req->rect.height = height;
    req->scanout_id = scanout_id;
    req->resource_id = resource_id;

    return gpu_cmd(sizeof(*req), VIRTIO_GPU_RESP_OK_NODATA);
}

static int gpu_transfer_to_host_2d(uint32_t resource_id, uint32_t x, uint32_t y,
                                   uint32_t width, uint32_t height)
{
    virtio_gpu_transfer_to_host_2d_t *req =
        (virtio_gpu_transfer_to_host_2d_t *)cmd_header(
            VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D);

    req->rect.x = x;
    req->rect.y = y;
    req->rect.width = width;
    req->rect.height = height;
    /* Byte offset of the rectangle's first pixel in the resource backing:
     * the device copies rows from here, not from (x, y) of the resource. */
    req->offset = (uint64_t)y * gpu.pitch + (uint64_t)x * 4;
    req->resource_id = resource_id;
    req->padding = 0;

    return gpu_cmd(sizeof(*req), VIRTIO_GPU_RESP_OK_NODATA);
}

static int gpu_resource_flush(uint32_t resource_id, uint32_t x, uint32_t y,
                              uint32_t width, uint32_t height)
{
    virtio_gpu_resource_flush_t *req =
        (virtio_gpu_resource_flush_t *)cmd_header(
            VIRTIO_GPU_CMD_RESOURCE_FLUSH);

    req->rect.x = x;
    req->rect.y = y;
    req->rect.width = width;
    req->rect.height = height;
    req->resource_id = resource_id;
    req->padding = 0;

    return gpu_cmd(sizeof(*req), VIRTIO_GPU_RESP_OK_NODATA);
}

/* ------------------------------------------------------------------ */
/* Scanout geometry                                                    */
/* ------------------------------------------------------------------ */

/* A report beyond any plausible display is a broken device answer. */
#define GPU_REPORT_MAX 16384u

/* Below this the text console is no longer worth using. */
#define GPU_MIN_WIDTH  320u
#define GPU_MIN_HEIGHT 240u

/*
 * Framebuffer memory budget: at most a quarter of the frames still free,
 * so the rest of the system keeps its memory.  Returns bytes.
 */
static uint32_t gpu_fb_budget(void)
{
    const size_t frames = pmm_free_frames();
    /* Clamp before multiplying: size_t is 32 bits on i386. */
    const size_t max_frames = 0xFFFFFFFFu / PMM_FRAME_SIZE;
    const uint32_t bytes = frames > max_frames
                               ? 0xFFFFFFFFu
                               : (uint32_t)frames * PMM_FRAME_SIZE;

    return bytes / 4;
}

/* Does w x h at 32 bpp fit in @budget bytes?  The largest geometry
 * (4096x4096) is 64 MiB, so the product stays in 32 bits. */
static bool gpu_mode_fits(uint32_t w, uint32_t h, uint32_t budget)
{
    return w != 0 && h != 0 && w * h <= budget / 4;
}

/*
 * Choose the framebuffer geometry from what scanout 0 reports.
 *
 * The reported size is what the user sees, so it wins; it is clamped to
 * the driver maximum and shrunk (aspect ratio preserved, whole 8-pixel
 * font cells) until it fits @budget_bytes.  A zero or implausible report
 * falls back to 1024x768.  Returns false when not even that fits.
 */
static bool gpu_choose_mode(uint32_t reported_w, uint32_t reported_h,
                            uint32_t budget_bytes, uint32_t *out_w,
                            uint32_t *out_h)
{
    uint32_t w = reported_w;
    uint32_t h = reported_h;

    if (w == 0 || h == 0 || w > GPU_REPORT_MAX || h > GPU_REPORT_MAX)
    {
        w = VIRTIO_GPU_DEFAULT_WIDTH;
        h = VIRTIO_GPU_DEFAULT_HEIGHT;
    }

    if (w > VIRTIO_GPU_MAX_WIDTH)
        w = VIRTIO_GPU_MAX_WIDTH;
    if (h > VIRTIO_GPU_MAX_HEIGHT)
        h = VIRTIO_GPU_MAX_HEIGHT;

    /* Whole font cells only: the text console is 8x8. */
    w &= ~7u;
    h &= ~7u;

    while (!gpu_mode_fits(w, h, budget_bytes) &&
           (w > GPU_MIN_WIDTH || h > GPU_MIN_HEIGHT))
    {
        w = (w * 3 / 4) & ~7u;
        h = (h * 3 / 4) & ~7u;
    }

    if (w < GPU_MIN_WIDTH || h < GPU_MIN_HEIGHT ||
        !gpu_mode_fits(w, h, budget_bytes))
        return false;

    *out_w = w;
    *out_h = h;
    return true;
}

/* One contiguous physical run for the framebuffer, rounded up to whole
 * frames.  @bytes is the exact backing length, not the rounded one. */
static bool gpu_alloc_fb(uint32_t w, uint32_t h, phys_addr_t *pa,
                        uint32_t *bytes)
{
    const uint32_t size = w * h * 4;
    const size_t frames = ((size_t)size + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE;

    if (!pmm_alloc_contiguous(frames, pa))
        return false;
    *bytes = size;
    return true;
}

/* ------------------------------------------------------------------ */
/* Public interface                                                    */
/* ------------------------------------------------------------------ */

int virtio_gpu_init_transport(const virtio_gpu_transport_t *transport)
{
    struct fb_info fb;
    uint32_t display_width = 0, display_height = 0;
    uint32_t width, height, fb_bytes = 0;
    phys_addr_t fb_pa = 0;

    if (!transport || !transport->queue || !transport->notify)
        return -1;

    memset(&gpu, 0, sizeof(gpu));
    gpu.tp = *transport;
    gpu.lock = (spinlock_t)SPINLOCK_INIT;

    gpu.cmd_pa = (uint64_t)pmm_alloc();
    if (!gpu.cmd_pa)
    {
        console_puts("[--] gpu: no memory for the control queue buffers\n");
        return -1;
    }
    gpu.cmd = phys_to_virt((phys_addr_t)gpu.cmd_pa);
    memset(gpu.cmd, 0, PMM_FRAME_SIZE);
    gpu.transport_ready = true;

    if (gpu_get_display_info(&display_width, &display_height) != 0)
    {
        console_puts("[--] gpu: no display info from the control queue\n");
        return -1;
    }

    /*
     * The framebuffer: one contiguous physical run reached through the
     * direct map.  The device gets the physical address in the backing
     * entry; the fb core draws through the virtual alias.  The geometry is
     * the scanout's own, clamped to the driver bounds and to free memory.
     */
    if (!gpu_choose_mode(display_width, display_height, gpu_fb_budget(),
                         &width, &height))
    {
        console_puts("[--] gpu: no usable framebuffer geometry\n");
        return -1;
    }

    if (width != display_width || height != display_height)
    {
        console_puts("[GPU] scanout 0 reported ");
        console_putdec(display_width);
        console_puts("x");
        console_putdec(display_height);
        console_puts(", using ");
        console_putdec(width);
        console_puts("x");
        console_putdec(height);
        console_puts("\n");
    }

    if (!gpu_alloc_fb(width, height, &fb_pa, &fb_bytes))
    {
        /* Total memory may be enough while a contiguous run is not:
         * retry once at the fallback geometry before giving up. */
        if (width == VIRTIO_GPU_DEFAULT_WIDTH &&
            height == VIRTIO_GPU_DEFAULT_HEIGHT)
        {
            console_puts("[--] gpu: no contiguous framebuffer memory\n");
            return -1;
        }

        console_puts("[GPU] no contiguous memory for ");
        console_putdec(width);
        console_puts("x");
        console_putdec(height);
        console_puts(", using 1024x768\n");
        width = VIRTIO_GPU_DEFAULT_WIDTH;
        height = VIRTIO_GPU_DEFAULT_HEIGHT;
        if (!gpu_alloc_fb(width, height, &fb_pa, &fb_bytes))
        {
            console_puts("[--] gpu: no contiguous framebuffer memory\n");
            return -1;
        }
    }

    gpu.fb_pa = fb_pa;
    gpu.width = width;
    gpu.height = height;
    gpu.pitch = width * 4;
    memset(phys_to_virt(fb_pa), 0, fb_bytes);

    if (gpu_resource_create_2d(GPU_RESOURCE_ID,
                              VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM, gpu.width,
                              gpu.height) != 0 ||
        gpu_resource_attach_backing(GPU_RESOURCE_ID, (uint64_t)fb_pa,
                                    fb_bytes) != 0 ||
        gpu_set_scanout(GPU_SCANOUT_ID, GPU_RESOURCE_ID, 0, 0, gpu.width,
                        gpu.height) != 0)
    {
        console_puts("[--] gpu: control queue command failed (response ");
        put_hex(gpu.last_resp, 4);
        console_puts(")\n");
        return -1;
    }

    fb.addr = (uintptr_t)phys_to_virt(fb_pa);
    fb.phys = (phys_addr_t)fb_pa;
    fb.width = gpu.width;
    fb.height = gpu.height;
    fb.pitch = gpu.pitch;
    fb.bpp = 32;
    fb.red_pos = 16; fb.red_mask = 8;
    fb.green_pos = 8; fb.green_mask = 8;
    fb.blue_pos = 0; fb.blue_mask = 8;

    if (!fb_init(&fb))
    {
        console_puts("[--] gpu: framebuffer descriptor rejected\n");
        return -1;
    }

    /* From here on the text console draws on the scanout.  The flush hook
     * pushes the damaged rectangles to the host. */
    gpu.active = true;
    fb_console_set_flush_hook(virtio_gpu_flush);
    if (!fb_console_init())
    {
        gpu.active = false;
        fb_console_set_flush_hook(NULL);
        console_puts("[--] gpu: framebuffer console init failed\n");
        return -1;
    }

    console_puts("[OK] gpu: virtio-gpu ");
    console_putdec(gpu.width);
    console_puts("x");
    console_putdec(gpu.height);
    console_puts(" framebuffer, scanout ");
    console_putdec(GPU_SCANOUT_ID);
    console_putc('\n');
    return 0;
}

bool virtio_gpu_active(void)
{
    return gpu.active;
}

void virtio_gpu_flush(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    uint32_t flags;

    if (!gpu.active || gpu.flush_broken || w == 0 || h == 0)
        return;
    if (x >= gpu.width || y >= gpu.height)
        return;
    if (w > gpu.width - x)
        w = gpu.width - x;
    if (h > gpu.height - y)
        h = gpu.height - y;

    spin_lock_irqsave(&gpu.lock, &flags);
    /* The host keeps a shadow image of the 2D resource: first copy the
     * damaged rectangle from our backing pages into it, then push that
     * rectangle to the scanout. */
    if (gpu_transfer_to_host_2d(GPU_RESOURCE_ID, x, y, w, h) != 0 ||
        gpu_resource_flush(GPU_RESOURCE_ID, x, y, w, h) != 0)
        gpu.flush_broken = true; /* don't burn the poll limit on every line */
    spin_unlock_irqrestore(&gpu.lock, flags);
}
