// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include "drvmgr_core.h"

#include <errno.h>
#include <log.h>
#include <string.h>
#include <svc_ipc.h>

/* ------------------------------------------------------------------ */
/* Freestanding-safe string & integer helpers                          */
/* ------------------------------------------------------------------ */

static void copy_str(char *dst, size_t dst_sz, const char *src)
{
    size_t i = 0;

    if (!dst || dst_sz == 0)
        return;
    if (src)
    {
        while (i + 1 < dst_sz && src[i] != '\0')
        {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

static int is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static int parse_u32(const char *s, uint32_t *out)
{
    uint64_t val = 0;
    uint32_t base = 10u;
    int any = 0;

    if (!s || !*s || !out)
        return -1;

    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
    {
        base = 16u;
        s += 2;
    }

    while (*s)
    {
        uint32_t d;
        if (*s >= '0' && *s <= '9')
            d = (uint32_t)(*s - '0');
        else if (base == 16u && *s >= 'a' && *s <= 'f')
            d = (uint32_t)(*s - 'a' + 10);
        else if (base == 16u && *s >= 'A' && *s <= 'F')
            d = (uint32_t)(*s - 'A' + 10);
        else
            return -1;

        val = val * base + d;
        if (val > 0xFFFFFFFFULL)
            return -1;
        any = 1;
        s++;
    }
    if (!any)
        return -1;
    *out = (uint32_t)val;
    return 0;
}

static int parse_bool(const char *s, uint8_t *out)
{
    if (!s || !out)
        return -1;
    if (strcmp(s, "1") == 0 || strcmp(s, "true") == 0 || strcmp(s, "yes") == 0)
    {
        *out = 1;
        return 0;
    }
    if (strcmp(s, "0") == 0 || strcmp(s, "false") == 0 || strcmp(s, "no") == 0)
    {
        *out = 0;
        return 0;
    }
    return -1;
}

static int parse_bus(const char *s, uint32_t *out)
{
    if (!s || !out)
        return -1;
    if (strcmp(s, "any") == 0 || strcmp(s, "*") == 0)
        *out = DRV_BUS_ANY;
    else if (strcmp(s, "pci") == 0)
        *out = DEVICE_BUS_PCI;
    else if (strcmp(s, "virtio-mmio") == 0 || strcmp(s, "virtio_mmio") == 0)
        *out = DEVICE_BUS_VIRTIO_MMIO;
    else if (strcmp(s, "platform") == 0)
        *out = DEVICE_BUS_PLATFORM;
    else if (strcmp(s, "isa") == 0)
        *out = DEVICE_BUS_ISA;
    else if (strcmp(s, "virtual") == 0)
        *out = DEVICE_BUS_VIRTUAL;
    else
        return -1;
    return 0;
}

static int parse_transport(const char *s, uint32_t *out)
{
    if (!s || !out)
        return -1;
    if (strcmp(s, "any") == 0 || strcmp(s, "*") == 0)
        *out = DRV_TRANSPORT_ANY;
    else if (strcmp(s, "pci") == 0)
        *out = DRV_TRANSPORT_PCI;
    else if (strcmp(s, "mmio") == 0)
        *out = DRV_TRANSPORT_MMIO;
    else if (strcmp(s, "pio") == 0 || strcmp(s, "port") == 0)
        *out = DRV_TRANSPORT_PIO;
    else
        return -1;
    return 0;
}

static int parse_kind(const char *s, uint32_t *out)
{
    if (!s || !out)
        return -1;
    if (strcmp(s, "block") == 0)
        *out = DEVICE_KIND_BLOCK;
    else if (strcmp(s, "net") == 0)
        *out = DEVICE_KIND_NET;
    else if (strcmp(s, "gpu") == 0)
        *out = DEVICE_KIND_GPU;
    else if (strcmp(s, "input") == 0)
        *out = DEVICE_KIND_INPUT;
    else if (strcmp(s, "audio") == 0)
        *out = DEVICE_KIND_AUDIO;
    else if (strcmp(s, "usb") == 0)
        *out = DEVICE_KIND_USB;
    else if (strcmp(s, "other") == 0)
        *out = DEVICE_KIND_OTHER;
    else
        return -1;
    return 0;
}

static void log_msg(const drvmgr_t *mgr, const char *msg)
{
    if (mgr && mgr->ops && mgr->ops->log && msg)
        mgr->ops->log(mgr->ops_ctx, msg);
}

static void log_pair(const drvmgr_t *mgr, const char *a, const char *b)
{
    char buf[128];
    size_t pos = 0;

    if (!mgr || !mgr->ops || !mgr->ops->log)
        return;
    if (a)
    {
        for (size_t i = 0; a[i] && pos + 1 < sizeof(buf); i++)
            buf[pos++] = a[i];
    }
    if (b)
    {
        for (size_t i = 0; b[i] && pos + 1 < sizeof(buf); i++)
            buf[pos++] = b[i];
    }
    buf[pos] = '\0';
    mgr->ops->log(mgr->ops_ctx, buf);
}

/* Structured audit event; nothing happens when the host installs no hook. */
static void audit_msg(const drvmgr_t *mgr, uint16_t event_id, int32_t error,
                      const char *msg)
{
    if (mgr && mgr->ops && mgr->ops->audit && msg)
        mgr->ops->audit(mgr->ops_ctx, event_id, error, msg);
}

/* ------------------------------------------------------------------ */
/* Initialization & manifest registry                                  */
/* ------------------------------------------------------------------ */

void drvmgr_init(drvmgr_t *mgr, uint32_t host_sdk_version,
                 const drvmgr_ops_t *ops, void *ops_ctx)
{
    if (!mgr)
        return;
    memset(mgr, 0, sizeof(*mgr));
    mgr->host_sdk_version = host_sdk_version ? host_sdk_version
                                             : MUPIX_DRV_SDK_VERSION;
    mgr->ops = ops;
    mgr->ops_ctx = ops_ctx;
    for (uint32_t i = 0; i < DRV_MAX_BINDINGS; i++)
    {
        mgr->bindings[i].manifest_idx = -1;
        mgr->bindings[i].driver_pid = -1;
    }
}

void drvmgr_manifest_defaults(drv_manifest_t *m)
{
    if (!m)
        return;
    memset(m, 0, sizeof(*m));
    m->bus_type = DRV_BUS_ANY;
    m->transport = DRV_TRANSPORT_ANY;
    m->priority = DRV_DEFAULT_PRIORITY;
    m->sdk_min = MUPIX_DRV_SDK_VERSION;
    m->sdk_max = MUPIX_DRV_SDK_VERSION;
    m->flags = DRV_MANIFEST_ENABLED;
    m->bind_timeout_ms = DRV_DEFAULT_BIND_TIMEOUT;
    m->max_restarts = DRV_DEFAULT_MAX_RESTARTS;
    m->window_ms = DRV_DEFAULT_WINDOW_MS;
    m->backoff_ms = DRV_DEFAULT_BACKOFF_MS;
}

static int manifest_has_matcher(const drv_manifest_t *m)
{
    return (m->flags & (DRV_MANIFEST_HAS_VENDOR | DRV_MANIFEST_HAS_DEVICE |
                        DRV_MANIFEST_HAS_CLASS | DRV_MANIFEST_HAS_KIND)) != 0;
}

int drvmgr_add_manifest(drvmgr_t *mgr, const drv_manifest_t *m)
{
    if (!mgr || !m)
        return -1;
    if (mgr->manifest_count >= DRV_MAX_MANIFESTS)
        return -1;
    if (!m->name[0] || !m->exec_path[0])
        return -1;
    /* A device id without a vendor id is never meaningful on any bus. */
    if ((m->flags & DRV_MANIFEST_HAS_DEVICE) &&
        !(m->flags & DRV_MANIFEST_HAS_VENDOR))
        return -1;
    /* Refuse catch-all manifests with no hardware match criteria. */
    if (!manifest_has_matcher(m))
        return -1;
    if (m->sdk_min == 0 || m->sdk_max < m->sdk_min)
        return -1;

    for (uint32_t i = 0; i < mgr->manifest_count; i++)
    {
        if (strcmp(mgr->manifests[i].name, m->name) == 0)
        {
            /*
             * Allow an enabled plug-in driver manifest (appended from
             * drivers/<pkg>/manifest.conf) to activate/override a disabled
             * base-profile placeholder of the same name.
             */
            if (!(mgr->manifests[i].flags & DRV_MANIFEST_ENABLED) &&
                (m->flags & DRV_MANIFEST_ENABLED))
            {
                mgr->manifests[i] = *m;
                if ((mgr->manifests[i].flags & DRV_MANIFEST_HAS_CLASS) &&
                    mgr->manifests[i].class_mask == 0)
                    mgr->manifests[i].class_mask = 0xFFFFFFu;
                if (mgr->manifests[i].bind_timeout_ms == 0)
                    mgr->manifests[i].bind_timeout_ms = DRV_DEFAULT_BIND_TIMEOUT;
                if (mgr->manifests[i].window_ms == 0)
                    mgr->manifests[i].window_ms = DRV_DEFAULT_WINDOW_MS;
                return (int)i;
            }
            return -1;
        }
    }

    const uint32_t idx = mgr->manifest_count++;
    mgr->manifests[idx] = *m;
    if ((mgr->manifests[idx].flags & DRV_MANIFEST_HAS_CLASS) &&
        mgr->manifests[idx].class_mask == 0)
        mgr->manifests[idx].class_mask = 0xFFFFFFu;
    if (mgr->manifests[idx].bind_timeout_ms == 0)
        mgr->manifests[idx].bind_timeout_ms = DRV_DEFAULT_BIND_TIMEOUT;
    if (mgr->manifests[idx].window_ms == 0)
        mgr->manifests[idx].window_ms = DRV_DEFAULT_WINDOW_MS;
    return (int)idx;
}

typedef struct parse_block_state
{
    drv_manifest_t cur;
    uint8_t active;
    uint8_t bad;
    uint8_t has_class;
    uint8_t has_subclass;
    uint8_t has_prog_if;
    uint8_t has_class_mask;
    uint32_t class_val;
    uint32_t subclass_val;
    uint32_t prog_if_val;
    uint32_t mask_val;
} parse_block_state_t;

static void parse_block_reset(parse_block_state_t *st)
{
    memset(st, 0, sizeof(*st));
    drvmgr_manifest_defaults(&st->cur);
}

static int parse_block_flush(drvmgr_t *mgr, parse_block_state_t *st)
{
    if (!st->active)
        return 0;

    if (!st->bad)
    {
        if (st->has_class || st->has_subclass || st->has_prog_if)
        {
            st->cur.flags |= DRV_MANIFEST_HAS_CLASS;
            if (st->has_subclass || st->has_prog_if)
            {
                st->cur.class_code =
                    ((st->class_val & 0xFFu) << 16) |
                    ((st->subclass_val & 0xFFu) << 8) |
                    (st->prog_if_val & 0xFFu);
                if (st->has_class_mask)
                {
                    st->cur.class_mask = st->mask_val;
                }
                else
                {
                    uint32_t mask = 0;
                    if (st->has_class)    mask |= 0xFF0000u;
                    if (st->has_subclass) mask |= 0x00FF00u;
                    if (st->has_prog_if)  mask |= 0x0000FFu;
                    st->cur.class_mask = mask;
                }
            }
            else if (st->class_val <= 0xFFu && !st->has_class_mask)
            {
                st->cur.class_code = (st->class_val & 0xFFu) << 16;
                st->cur.class_mask = 0xFF0000u;
            }
            else
            {
                st->cur.class_code = st->class_val & 0xFFFFFFu;
                st->cur.class_mask = st->has_class_mask ? st->mask_val
                                                        : 0xFFFFFFu;
            }
        }

        if (drvmgr_add_manifest(mgr, &st->cur) >= 0)
        {
            st->active = 0;
            return 1;
        }
    }

    log_pair(mgr, "skipping invalid driver manifest: ",
             st->cur.name[0] ? st->cur.name : "(unnamed)");
    st->active = 0;
    return 0;
}

static void strip_quotes(char *val)
{
    const size_t n = strlen(val);
    if (n >= 2 && val[0] == '"' && val[n - 1] == '"')
    {
        for (size_t i = 0; i + 2 < n; i++)
            val[i] = val[i + 1];
        val[n - 2] = '\0';
    }
}

int drvmgr_parse_manifests(drvmgr_t *mgr, const char *text, size_t len)
{
    parse_block_state_t st;
    int added = 0;
    size_t pos = 0;

    if (!mgr || (!text && len > 0))
        return -1;

    parse_block_reset(&st);

    while (pos < len)
    {
        char line[160];
        size_t lpos = 0;

        while (pos < len && text[pos] != '\n')
        {
            if (lpos + 1 < sizeof(line))
                line[lpos++] = text[pos];
            pos++;
        }
        if (pos < len && text[pos] == '\n')
            pos++;
        line[lpos] = '\0';

        /* Strip inline comments unless inside quotes. */
        int in_quote = 0;
        for (size_t i = 0; line[i]; i++)
        {
            if (line[i] == '"')
                in_quote = !in_quote;
            else if (!in_quote && line[i] == '#')
            {
                line[i] = '\0';
                break;
            }
        }

        char *s = line;
        while (*s && is_space(*s))
            s++;
        size_t slen = strlen(s);
        while (slen > 0 && is_space(s[slen - 1]))
            s[--slen] = '\0';
        if (slen == 0)
            continue;

        /* Section headers: [driver] starts a new manifest; [match]/[resources]
         * are accepted sub-sections within the current [driver] (CON.md style). */
        if (s[0] == '[' && s[slen - 1] == ']')
        {
            if (strcmp(s, "[driver]") == 0)
            {
                added += parse_block_flush(mgr, &st);
                parse_block_reset(&st);
                st.active = 1;
            }
            else if (strcmp(s, "[match]") == 0 || strcmp(s, "[resources]") == 0)
            {
                if (!st.active)
                {
                    parse_block_reset(&st);
                    st.active = 1;
                    st.bad = 1;
                }
            }
            else
            {
                /* Unknown section closes any prior block and marks bad. */
                added += parse_block_flush(mgr, &st);
                parse_block_reset(&st);
                st.active = 1;
                st.bad = 1;
            }
            continue;
        }

        if (!st.active)
            continue;

        char *eq = 0;
        for (char *p = s; *p; p++)
        {
            if (*p == '=')
            {
                eq = p;
                break;
            }
        }
        if (!eq)
        {
            st.bad = 1;
            continue;
        }

        *eq = '\0';
        char *key = s;
        char *val = eq + 1;

        size_t klen = strlen(key);
        while (klen > 0 && is_space(key[klen - 1]))
            key[--klen] = '\0';
        while (*val && is_space(*val))
            val++;
        size_t vlen = strlen(val);
        while (vlen > 0 && is_space(val[vlen - 1]))
            val[--vlen] = '\0';
        strip_quotes(val);

        uint32_t u32 = 0;
        uint8_t bval = 0;

        if (strcmp(key, "name") == 0)
        {
            copy_str(st.cur.name, sizeof(st.cur.name), val);
        }
        else if (strcmp(key, "exec") == 0 || strcmp(key, "executable") == 0)
        {
            copy_str(st.cur.exec_path, sizeof(st.cur.exec_path), val);
        }
        else if (strcmp(key, "interface") == 0 || strcmp(key, "iface") == 0)
        {
            copy_str(st.cur.iface, sizeof(st.cur.iface), val);
        }
        else if (strcmp(key, "version") == 0)
        {
            /* Informational manifest version string; accepted cleanly. */
        }
        else if (strcmp(key, "bus") == 0)
        {
            if (parse_bus(val, &st.cur.bus_type) < 0)
                st.bad = 1;
        }
        else if (strcmp(key, "transport") == 0)
        {
            if (parse_transport(val, &st.cur.transport) < 0)
                st.bad = 1;
        }
        else if (strcmp(key, "kind") == 0)
        {
            if (parse_kind(val, &st.cur.kind) < 0)
                st.bad = 1;
            else
                st.cur.flags |= DRV_MANIFEST_HAS_KIND;
        }
        else if (strcmp(key, "vendor") == 0 || strcmp(key, "vendor_id") == 0)
        {
            if (parse_u32(val, &u32) < 0)
                st.bad = 1;
            else
            {
                st.cur.vendor_id = u32;
                st.cur.flags |= DRV_MANIFEST_HAS_VENDOR;
            }
        }
        else if (strcmp(key, "device") == 0 || strcmp(key, "device_id") == 0)
        {
            if (parse_u32(val, &u32) < 0)
                st.bad = 1;
            else
            {
                st.cur.device_id = u32;
                st.cur.flags |= DRV_MANIFEST_HAS_DEVICE;
            }
        }
        else if (strcmp(key, "class") == 0 || strcmp(key, "class_code") == 0)
        {
            if (parse_u32(val, &u32) < 0)
                st.bad = 1;
            else
            {
                st.has_class = 1;
                st.class_val = u32;
            }
        }
        else if (strcmp(key, "subclass") == 0)
        {
            if (parse_u32(val, &u32) < 0 || u32 > 0xFFu)
                st.bad = 1;
            else
            {
                st.has_subclass = 1;
                st.subclass_val = u32;
            }
        }
        else if (strcmp(key, "prog_if") == 0)
        {
            if (parse_u32(val, &u32) < 0 || u32 > 0xFFu)
                st.bad = 1;
            else
            {
                st.has_prog_if = 1;
                st.prog_if_val = u32;
            }
        }
        else if (strcmp(key, "class_mask") == 0)
        {
            if (parse_u32(val, &u32) < 0)
                st.bad = 1;
            else
            {
                st.has_class_mask = 1;
                st.mask_val = u32;
            }
        }
        else if (strcmp(key, "priority") == 0)
        {
            if (parse_u32(val, &st.cur.priority) < 0)
                st.bad = 1;
        }
        else if (strcmp(key, "sdk_min") == 0)
        {
            if (parse_u32(val, &st.cur.sdk_min) < 0)
                st.bad = 1;
        }
        else if (strcmp(key, "sdk_max") == 0)
        {
            if (parse_u32(val, &st.cur.sdk_max) < 0)
                st.bad = 1;
        }
        else if (strcmp(key, "enabled") == 0)
        {
            if (parse_bool(val, &bval) < 0)
                st.bad = 1;
            else if (bval)
                st.cur.flags |= DRV_MANIFEST_ENABLED;
            else
                st.cur.flags &= ~DRV_MANIFEST_ENABLED;
        }
        else if (strcmp(key, "mmio") == 0)
        {
            if (parse_bool(val, &bval) < 0)
                st.bad = 1;
            else if (bval)
                st.cur.flags |= DRV_MANIFEST_REQ_MMIO;
            else
                st.cur.flags &= ~DRV_MANIFEST_REQ_MMIO;
        }
        else if (strcmp(key, "pio") == 0 || strcmp(key, "ports") == 0)
        {
            if (parse_bool(val, &bval) < 0)
                st.bad = 1;
            else if (bval)
                st.cur.flags |= DRV_MANIFEST_REQ_PIO;
            else
                st.cur.flags &= ~DRV_MANIFEST_REQ_PIO;
        }
        else if (strcmp(key, "dma") == 0)
        {
            if (parse_bool(val, &bval) < 0)
                st.bad = 1;
            else if (bval)
                st.cur.flags |= DRV_MANIFEST_REQ_DMA;
            else
                st.cur.flags &= ~DRV_MANIFEST_REQ_DMA;
        }
        else if (strcmp(key, "irq") == 0 || strcmp(key, "interrupts") == 0)
        {
            if (parse_bool(val, &bval) < 0)
                st.bad = 1;
            else if (bval)
                st.cur.flags |= DRV_MANIFEST_REQ_IRQ;
            else
                st.cur.flags &= ~DRV_MANIFEST_REQ_IRQ;
        }
        else if (strcmp(key, "bind_timeout_ms") == 0)
        {
            if (parse_u32(val, &st.cur.bind_timeout_ms) < 0)
                st.bad = 1;
        }
        else if (strcmp(key, "max_restarts") == 0)
        {
            if (parse_u32(val, &st.cur.max_restarts) < 0)
                st.bad = 1;
        }
        else if (strcmp(key, "window_ms") == 0)
        {
            if (parse_u32(val, &st.cur.window_ms) < 0)
                st.bad = 1;
        }
        else if (strcmp(key, "backoff_ms") == 0)
        {
            if (parse_u32(val, &st.cur.backoff_ms) < 0)
                st.bad = 1;
        }
        else
        {
            st.bad = 1;
        }
    }

    added += parse_block_flush(mgr, &st);
    return added;
}

/* ------------------------------------------------------------------ */
/* Deterministic candidate selection (DRIVER_MODEL.md rules)           */
/* ------------------------------------------------------------------ */

static int transport_matches(uint32_t want_transport,
                             const mupix_device_info_t *dev)
{
    switch (want_transport)
    {
    case DRV_TRANSPORT_ANY:
        return 1;
    case DRV_TRANSPORT_PCI:
        return dev->bus_type == DEVICE_BUS_PCI;
    case DRV_TRANSPORT_MMIO:
        return dev->mmio_size > 0;
    case DRV_TRANSPORT_PIO:
        return dev->io_size > 0;
    default:
        return 0;
    }
}

/*
 * Evaluate one manifest against @dev (ignoring SDK version first so callers
 * can distinguish SDK mismatch from a non-match).
 */
static drv_match_tier_t evaluate_manifest_hw(const drv_manifest_t *m,
                                             const mupix_device_info_t *dev)
{
    if (!(m->flags & DRV_MANIFEST_ENABLED))
        return DRV_MATCH_NONE;

    if (m->bus_type != DRV_BUS_ANY && m->bus_type != dev->bus_type)
        return DRV_MATCH_NONE;

    if (!transport_matches(m->transport, dev))
        return DRV_MATCH_NONE;

    if ((m->flags & DRV_MANIFEST_REQ_MMIO) && dev->mmio_size == 0)
        return DRV_MATCH_NONE;
    if ((m->flags & DRV_MANIFEST_REQ_PIO) && dev->io_size == 0)
        return DRV_MATCH_NONE;

    if ((m->flags & DRV_MANIFEST_HAS_VENDOR) && dev->vendor_id != m->vendor_id)
        return DRV_MATCH_NONE;
    if ((m->flags & DRV_MANIFEST_HAS_DEVICE) && dev->device_id != m->device_id)
        return DRV_MATCH_NONE;
    if ((m->flags & DRV_MANIFEST_HAS_CLASS) &&
        ((dev->class_code & m->class_mask) != (m->class_code & m->class_mask)))
        return DRV_MATCH_NONE;
    if ((m->flags & DRV_MANIFEST_HAS_KIND) && dev->kind != m->kind)
        return DRV_MATCH_NONE;

    if ((m->flags & (DRV_MANIFEST_HAS_VENDOR | DRV_MANIFEST_HAS_DEVICE)) ==
        (DRV_MANIFEST_HAS_VENDOR | DRV_MANIFEST_HAS_DEVICE))
        return DRV_MATCH_EXACT_ID;
    if (m->flags & DRV_MANIFEST_HAS_VENDOR)
        return DRV_MATCH_VENDOR;
    if (m->flags & DRV_MANIFEST_HAS_CLASS)
        return DRV_MATCH_CLASS;
    if (m->flags & DRV_MANIFEST_HAS_KIND)
        return DRV_MATCH_KIND;
    return DRV_MATCH_NONE;
}

void drvmgr_select_driver(const drvmgr_t *mgr, const mupix_device_info_t *dev,
                          drv_match_result_t *out)
{
    int32_t best_idx = -1;
    drv_match_tier_t best_tier = DRV_MATCH_NONE;
    uint32_t best_prio = 0;
    uint32_t tie_count = 0;
    uint32_t candidates = 0;
    uint8_t saw_sdk_mismatch = 0;

    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    out->manifest_idx = -1;
    out->error = DRV_ERR_NO_MATCH;

    if (!mgr || !dev)
        return;

    for (uint32_t i = 0; i < mgr->manifest_count; i++)
    {
        const drv_manifest_t *m = &mgr->manifests[i];
        const drv_match_tier_t tier = evaluate_manifest_hw(m, dev);
        if (tier == DRV_MATCH_NONE)
            continue;

        if (mgr->host_sdk_version < m->sdk_min ||
            mgr->host_sdk_version > m->sdk_max)
        {
            saw_sdk_mismatch = 1;
            continue;
        }

        candidates++;
        if (best_idx < 0 || tier > best_tier ||
            (tier == best_tier && m->priority > best_prio))
        {
            best_idx = (int32_t)i;
            best_tier = tier;
            best_prio = m->priority;
            tie_count = 1;
        }
        else if (tier == best_tier && m->priority == best_prio)
        {
            tie_count++;
        }
    }

    out->candidate_count = candidates;
    out->top_tie_count = tie_count;
    out->tier = best_tier;

    if (candidates == 0)
    {
        out->manifest_idx = -1;
        out->tier = DRV_MATCH_NONE;
        out->error = saw_sdk_mismatch ? DRV_ERR_SDK_MISMATCH : DRV_ERR_NO_MATCH;
        return;
    }

    if (tie_count > 1)
    {
        /* DRIVER_MODEL.md: unresolved ambiguity keeps the device unbound. */
        out->manifest_idx = -1;
        out->error = DRV_ERR_AMBIGUOUS;
        return;
    }

    out->manifest_idx = best_idx;
    out->error = DRV_ERR_NONE;
}

/* ------------------------------------------------------------------ */
/* Binding table helpers                                               */
/* ------------------------------------------------------------------ */

static drv_binding_t *find_binding_by_id_gen(drvmgr_t *mgr, uint32_t dev_id,
                                             uint32_t dev_gen)
{
    for (uint32_t i = 0; i < DRV_MAX_BINDINGS; i++)
    {
        drv_binding_t *b = &mgr->bindings[i];
        if (b->in_use && b->dev.dev_id == dev_id && b->dev.dev_gen == dev_gen)
            return b;
    }
    return 0;
}

static drv_binding_t *find_binding_by_id(drvmgr_t *mgr, uint32_t dev_id)
{
    for (uint32_t i = 0; i < DRV_MAX_BINDINGS; i++)
    {
        drv_binding_t *b = &mgr->bindings[i];
        if (b->in_use && b->dev.dev_id == dev_id)
            return b;
    }
    return 0;
}

static drv_binding_t *alloc_binding(drvmgr_t *mgr)
{
    for (uint32_t i = 0; i < DRV_MAX_BINDINGS; i++)
    {
        if (!mgr->bindings[i].in_use)
        {
            drv_binding_t *b = &mgr->bindings[i];
            memset(b, 0, sizeof(*b));
            b->in_use = 1;
            b->manifest_idx = -1;
            b->driver_pid = -1;
            return b;
        }
    }
    return 0;
}

static void clear_binding(drv_binding_t *b)
{
    memset(b, 0, sizeof(*b));
    b->manifest_idx = -1;
    b->driver_pid = -1;
}

static void record_failure_and_backoff(drvmgr_t *mgr, drv_binding_t *b,
                                       drv_error_t err, uint64_t now_ms)
{
    uint32_t max_r = DRV_DEFAULT_MAX_RESTARTS;
    uint32_t win_ms = DRV_DEFAULT_WINDOW_MS;
    uint32_t base_backoff = DRV_DEFAULT_BACKOFF_MS;

    if (b->manifest_idx >= 0 && (uint32_t)b->manifest_idx < mgr->manifest_count)
    {
        const drv_manifest_t *m = &mgr->manifests[b->manifest_idx];
        max_r = m->max_restarts;
        win_ms = m->window_ms;
        base_backoff = m->backoff_ms;
    }

    b->driver_pid = -1;
    b->owner_gen = 0;
    b->stopping = 0;
    b->term_sent = 0;
    b->kill_sent = 0;
    b->last_error = err;

    /* Prune restart timestamps outside the sliding observation window. */
    uint32_t keep = 0;
    for (uint32_t i = 0; i < b->restart_hist_count; i++)
    {
        if (now_ms >= b->restart_hist[i] &&
            (now_ms - b->restart_hist[i]) < (uint64_t)win_ms)
        {
            b->restart_hist[keep++] = b->restart_hist[i];
        }
    }
    b->restart_hist_count = keep;

    if (max_r == 0 || b->restart_hist_count >= max_r)
    {
        b->bind_state = DRV_BIND_FAILED;
        b->last_error = DRV_ERR_BUDGET_EXHAUSTED;
        b->flags &= ~DRV_BIND_FLAG_BACKOFF;
        log_pair(mgr, "driver restart budget exhausted for ", b->dev.name);
        audit_msg(mgr, LOG_EVENT_SERVICE_CRASH, -EAGAIN,
                  "driver restart budget exhausted");
        return;
    }

    if (b->restart_hist_count < DRV_MAX_RESTART_HISTORY)
        b->restart_hist[b->restart_hist_count++] = now_ms;
    b->restarts++;

    uint32_t shift = b->restart_hist_count > 1 ? (b->restart_hist_count - 1) : 0;
    if (shift > 6u)
        shift = 6u;
    uint64_t delay = (uint64_t)base_backoff << shift;
    if (delay > DRV_MAX_BACKOFF_MS)
        delay = DRV_MAX_BACKOFF_MS;

    b->bind_state = DRV_BIND_UNBOUND;
    b->flags |= DRV_BIND_FLAG_BACKOFF;
    b->backoff_until_ms = now_ms + delay;
    audit_msg(mgr, LOG_EVENT_SERVICE_RESTART, 0, "driver restart scheduled");
}

static void start_stop_driver(drvmgr_t *mgr, drv_binding_t *b, uint64_t now_ms)
{
    if (b->driver_pid <= 0)
    {
        b->stopping = 0;
        b->term_sent = 0;
        b->kill_sent = 0;
        return;
    }
    if (!b->term_sent)
    {
        if (mgr->ops && mgr->ops->stop_driver)
            mgr->ops->stop_driver(mgr->ops_ctx, b->driver_pid, 0);
        b->stopping = 1;
        b->term_sent = 1;
        b->stop_start_ms = now_ms;
    }
}

/* ------------------------------------------------------------------ */
/* Snapshot synchronization & event handling                           */
/* ------------------------------------------------------------------ */

static int exec_paths_match(const char *a, const char *b)
{
    if (!a || !b)
        return 0;
    if (*a == '/')
        a++;
    if (*b == '/')
        b++;
    return strcmp(a, b) == 0;
}

/*
 * Adopt a live PID 1-supervised driver process matching @b's active kernel
 * (dev_id, dev_gen, owner_gen).  Allows drvmgr to survive restarts without
 * losing supervision or drvctl unbind/rebind control over running drivers.
 */
static int try_adopt_driver(drvmgr_t *mgr, drv_binding_t *b,
                            const mupix_svc_drv_info_t *live, int live_count)
{
    if (!mgr || !b || !live || live_count <= 0)
        return 0;

    for (int i = 0; i < live_count; i++)
    {
        const mupix_svc_drv_info_t *d = &live[i];
        if (d->state != SVC_DRV_STATE_RUNNING || d->pid <= 0)
            continue;
        if (d->dev_id != b->dev.dev_id || d->dev_gen != b->dev.dev_gen ||
            d->owner_gen != b->dev.owner_gen)
            continue;

        int32_t manifest_idx = -1;
        drv_match_tier_t tier = DRV_MATCH_NONE;
        uint32_t candidates = 0;
        drv_match_result_t match;

        drvmgr_select_driver(mgr, &b->dev, &match);
        candidates = match.candidate_count;
        if (match.manifest_idx >= 0 &&
            exec_paths_match(mgr->manifests[match.manifest_idx].exec_path,
                             d->exec_path))
        {
            manifest_idx = match.manifest_idx;
            tier = match.tier;
        }
        else
        {
            for (uint32_t mi = 0; mi < mgr->manifest_count; mi++)
            {
                if (exec_paths_match(mgr->manifests[mi].exec_path,
                                     d->exec_path))
                {
                    manifest_idx = (int32_t)mi;
                    tier = match.tier;
                    break;
                }
            }
        }

        b->driver_pid = d->pid;
        b->owner_gen = d->owner_gen;
        b->manifest_idx = manifest_idx;
        b->match_tier = tier;
        b->candidate_count = candidates;
        b->stopping = 0;
        b->term_sent = 0;
        b->kill_sent = 0;
        b->flags &= ~(DRV_BIND_FLAG_BACKOFF | DRV_BIND_FLAG_MANUAL);
        b->bind_state = DRV_BIND_BOUND;
        b->last_error = DRV_ERR_NONE;
        log_pair(mgr, "adopted live driver: ", b->dev.name);
        audit_msg(mgr, LOG_EVENT_DEV_CLAIM, 0, b->dev.name);
        return 1;
    }
    return 0;
}

int drvmgr_resync(drvmgr_t *mgr, uint64_t now_ms)
{
    mupix_device_info_t snap[DRV_MAX_BINDINGS];
    mupix_svc_drv_info_t live_drvs[SVC_DRV_LIST_MAX];
    uint8_t seen[DRV_MAX_BINDINGS];
    uint64_t seq = 0;
    int live_count = 0;

    if (!mgr || !mgr->ops || !mgr->ops->device_list)
        return -EINVAL;

    const int n = mgr->ops->device_list(mgr->ops_ctx, snap,
                                        DRV_MAX_BINDINGS, &seq);
    if (n < 0)
        return n;

    if (mgr->ops->list_drivers)
    {
        const int lc = mgr->ops->list_drivers(mgr->ops_ctx, live_drvs,
                                              SVC_DRV_LIST_MAX);
        if (lc > 0)
            live_count = lc;
    }

    memset(seen, 0, sizeof(seen));
    mgr->last_seq = seq;
    mgr->synced = 1;
    mgr->need_resync = 0;
    mgr->full_resyncs++;

    /* Reconcile existing bindings against the fresh kernel snapshot. */
    for (uint32_t bi = 0; bi < DRV_MAX_BINDINGS; bi++)
    {
        drv_binding_t *b = &mgr->bindings[bi];
        if (!b->in_use)
            continue;

        int match = -1;
        for (int si = 0; si < n; si++)
        {
            if (snap[si].dev_id == b->dev.dev_id &&
                snap[si].dev_gen == b->dev.dev_gen)
            {
                match = si;
                break;
            }
        }

        if (match < 0)
        {
            /* Device was removed or slot generation changed: stop driver & drop. */
            if (b->driver_pid > 0 && mgr->ops->stop_driver)
                mgr->ops->stop_driver(mgr->ops_ctx, b->driver_pid, 0);
            clear_binding(b);
            continue;
        }

        seen[match] = 1;
        b->dev = snap[match];

        if (b->dev.state == DEVICE_STATE_QUARANTINED)
        {
            if (b->driver_pid > 0 && mgr->ops->stop_driver)
                mgr->ops->stop_driver(mgr->ops_ctx, b->driver_pid, 0);
            if (b->bind_state != DRV_BIND_QUARANTINED)
            {
                log_pair(mgr, "device quarantined (unquiesced DMA): ",
                         b->dev.name);
                audit_msg(mgr, LOG_EVENT_DEV_QUARANTINE, -EIO, b->dev.name);
            }
            b->driver_pid = -1;
            b->owner_gen = 0;
            b->manifest_idx = -1;
            b->stopping = 0;
            b->term_sent = 0;
            b->kill_sent = 0;
            b->flags &= ~DRV_BIND_FLAG_BACKOFF;
            b->bind_state = DRV_BIND_QUARANTINED;
            b->last_error = DRV_ERR_QUARANTINED;
        }
        else if (b->dev.owner_kind == DEVICE_OWNER_KERNEL)
        {
            if (b->driver_pid > 0 && mgr->ops->stop_driver)
                mgr->ops->stop_driver(mgr->ops_ctx, b->driver_pid, 0);
            b->driver_pid = -1;
            b->owner_gen = 0;
            b->manifest_idx = -1;
            b->stopping = 0;
            b->bind_state = DRV_BIND_KERNEL_OWNED;
            b->last_error = DRV_ERR_NONE;
        }
        else if (b->dev.owner_kind == DEVICE_OWNER_USER)
        {
            const int ours = (b->bind_state == DRV_BIND_BINDING ||
                              b->bind_state == DRV_BIND_BOUND) &&
                             b->owner_gen != 0 &&
                             b->dev.owner_gen == b->owner_gen;
            if (!ours && !try_adopt_driver(mgr, b, live_drvs, live_count))
            {
                if (b->driver_pid > 0 && mgr->ops->stop_driver)
                    mgr->ops->stop_driver(mgr->ops_ctx, b->driver_pid, 0);
                b->driver_pid = -1;
                b->owner_gen = 0;
                b->manifest_idx = -1;
                b->stopping = 0;
                b->bind_state = DRV_BIND_EXTERNAL_OWNED;
                b->last_error = DRV_ERR_NONE;
            }
        }
        else
        {
            /* Kernel reports DEVICE_OWNER_NONE. */
            if (b->bind_state == DRV_BIND_KERNEL_OWNED ||
                b->bind_state == DRV_BIND_EXTERNAL_OWNED)
            {
                b->bind_state = DRV_BIND_UNBOUND;
                b->last_error = DRV_ERR_NONE;
            }
            else if ((b->bind_state == DRV_BIND_BINDING ||
                      b->bind_state == DRV_BIND_BOUND) && !b->stopping)
            {
                /* Ownership was unexpectedly lost (e.g. driver closed claim_fd). */
                if (b->driver_pid > 0 && mgr->ops->stop_driver)
                    mgr->ops->stop_driver(mgr->ops_ctx, b->driver_pid, 0);
                record_failure_and_backoff(mgr, b, DRV_ERR_DRIVER_CRASHED, now_ms);
            }
        }
    }

    /* Insert newly discovered devices. */
    for (int si = 0; si < n; si++)
    {
        if (seen[si])
            continue;
        drv_binding_t *b = alloc_binding(mgr);
        if (!b)
            break;
        b->dev = snap[si];
        if (b->dev.state == DEVICE_STATE_QUARANTINED)
        {
            b->bind_state = DRV_BIND_QUARANTINED;
            b->last_error = DRV_ERR_QUARANTINED;
        }
        else if (b->dev.owner_kind == DEVICE_OWNER_KERNEL)
            b->bind_state = DRV_BIND_KERNEL_OWNED;
        else if (b->dev.owner_kind == DEVICE_OWNER_USER)
        {
            if (!try_adopt_driver(mgr, b, live_drvs, live_count))
                b->bind_state = DRV_BIND_EXTERNAL_OWNED;
        }
        else
            b->bind_state = DRV_BIND_UNBOUND;
    }

    return n;
}

static void handle_device_event(drvmgr_t *mgr, const mupix_device_event_t *ev,
                                uint64_t now_ms)
{
    mgr->events_processed++;

    switch (ev->type)
    {
    case DEVICE_EVENT_ADDED:
        /* Need full 128-byte descriptor (vendor/device/class/MMIO) for matching. */
        mgr->need_resync = 1;
        break;

    case DEVICE_EVENT_REMOVED:
    {
        drv_binding_t *b = find_binding_by_id_gen(mgr, ev->dev_id, ev->dev_gen);
        if (b)
        {
            if (b->driver_pid > 0 && mgr->ops && mgr->ops->stop_driver)
                mgr->ops->stop_driver(mgr->ops_ctx, b->driver_pid, 0);
            log_pair(mgr, "device removed: ", b->dev.name);
            audit_msg(mgr, LOG_EVENT_DEV_RELEASE, 0, b->dev.name);
            clear_binding(b);
        }
        break;
    }

    case DEVICE_EVENT_CLAIMED:
    {
        drv_binding_t *b = find_binding_by_id_gen(mgr, ev->dev_id, ev->dev_gen);
        if (!b || b->owner_gen != ev->owner_gen)
            mgr->need_resync = 1;
        break;
    }

    case DEVICE_EVENT_RELEASED:
    case DEVICE_EVENT_REVOKED:
    {
        drv_binding_t *b = find_binding_by_id_gen(mgr, ev->dev_id, ev->dev_gen);
        if (!b)
        {
            mgr->need_resync = 1;
            break;
        }
        b->dev.owner_kind = DEVICE_OWNER_NONE;
        b->dev.owner_pid = 0;
        b->dev.state = DEVICE_STATE_UNBOUND;
        b->dev.owner_gen = ev->owner_gen;

        if (b->bind_state == DRV_BIND_KERNEL_OWNED ||
            b->bind_state == DRV_BIND_EXTERNAL_OWNED)
        {
            b->bind_state = DRV_BIND_UNBOUND;
            b->last_error = DRV_ERR_NONE;
        }
        else if ((b->bind_state == DRV_BIND_BINDING ||
                  b->bind_state == DRV_BIND_BOUND) && !b->stopping)
        {
            /* Our driver released/lost its claim without an explicit unbind. */
            if (b->driver_pid > 0 && mgr->ops)
            {
                int exit_st = 0;
                if (mgr->ops->stop_driver)
                    mgr->ops->stop_driver(mgr->ops_ctx, b->driver_pid, 0);
                if (mgr->ops->poll_driver_pid)
                    (void)mgr->ops->poll_driver_pid(mgr->ops_ctx,
                                                    b->driver_pid, &exit_st);
            }
            record_failure_and_backoff(mgr, b, DRV_ERR_DRIVER_CRASHED, now_ms);
        }
        /*
         * Resync immediately after RELEASED/REVOKED so we observe kernel
         * DEVICE_STATE_QUARANTINED (unquiesced DMA) before retrying claims.
         */
        mgr->need_resync = 1;
        break;
    }

    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* Matching, exclusive claiming, and driver lifecycle step             */
/* ------------------------------------------------------------------ */

static void try_bind_device(drvmgr_t *mgr, drv_binding_t *b, uint64_t now_ms)
{
    drv_match_result_t match;

    if (b->bind_state == DRV_BIND_QUARANTINED ||
        b->dev.state == DEVICE_STATE_QUARANTINED)
        return;
    if (b->flags & DRV_BIND_FLAG_MANUAL)
        return;
    if (b->flags & DRV_BIND_FLAG_BACKOFF)
    {
        if (now_ms < b->backoff_until_ms)
            return;
        b->flags &= ~DRV_BIND_FLAG_BACKOFF;
    }

    drvmgr_select_driver(mgr, &b->dev, &match);
    b->candidate_count = match.candidate_count;
    b->match_tier = match.tier;

    if (match.manifest_idx < 0)
    {
        b->manifest_idx = -1;
        b->last_error = match.error;
        b->bind_state = (match.error == DRV_ERR_AMBIGUOUS)
                            ? DRV_BIND_AMBIGUOUS
                            : DRV_BIND_UNBOUND;
        return;
    }

    const drv_manifest_t *drv = &mgr->manifests[match.manifest_idx];
    if (!mgr->ops || !mgr->ops->device_claim || !mgr->ops->spawn_driver)
        return;

    uint32_t owner_gen = 0;
    const int claim_fd = mgr->ops->device_claim(
        mgr->ops_ctx, b->dev.dev_id, b->dev.dev_gen,
        DEVICE_ACCESS_READ | DEVICE_ACCESS_WRITE | DEVICE_ACCESS_TRANSFER,
        &owner_gen);

    if (claim_fd < 0)
    {
        if (claim_fd == -EBUSY)
        {
            mgr->claim_conflicts++;
            b->last_error = DRV_ERR_CLAIM_BUSY;
            b->bind_state = DRV_BIND_EXTERNAL_OWNED;
            mgr->need_resync = 1;
        }
        else if (claim_fd == -ENODEV)
        {
            b->last_error = DRV_ERR_STALE_GEN;
            mgr->need_resync = 1;
        }
        else
        {
            b->manifest_idx = match.manifest_idx;
            record_failure_and_backoff(mgr, b, DRV_ERR_CLAIM_BUSY, now_ms);
        }
        return;
    }

    int pid = -1;
    const int rc = mgr->ops->spawn_driver(mgr->ops_ctx, drv, &b->dev,
                                          claim_fd, owner_gen, &pid);
    if (rc < 0 || pid <= 0)
    {
        /* Partial-init rollback: immediately revoke and close the claim cap. */
        if (mgr->ops->device_release)
            mgr->ops->device_release(mgr->ops_ctx, claim_fd);
        if (mgr->ops->close_fd)
            mgr->ops->close_fd(mgr->ops_ctx, claim_fd);
        b->manifest_idx = match.manifest_idx;
        audit_msg(mgr, LOG_EVENT_DEV_RELEASE, 0, b->dev.name);
        record_failure_and_backoff(mgr, b, DRV_ERR_SPAWN_FAILED, now_ms);
        return;
    }

    /*
     * Close drvmgr's local copy of claim_fd so the spawned driver instance
     * holds the sole handle; a driver crash then triggers automatic kernel
     * ownership release and DEVICE_EVENT_RELEASED.
     */
    if (mgr->ops->close_fd)
        mgr->ops->close_fd(mgr->ops_ctx, claim_fd);

    b->manifest_idx = match.manifest_idx;
    b->driver_pid = pid;
    b->owner_gen = owner_gen;
    b->dev.owner_kind = DEVICE_OWNER_USER;
    b->dev.owner_gen = owner_gen;
    b->dev.state = DEVICE_STATE_CLAIMED;
    b->bind_state = DRV_BIND_BINDING;
    b->last_error = DRV_ERR_NONE;
    b->bind_start_ms = now_ms;
    b->stopping = 0;
    b->term_sent = 0;
    b->kill_sent = 0;
    audit_msg(mgr, LOG_EVENT_DEV_CLAIM, 0, b->dev.name);
}

static void step_active_drivers(drvmgr_t *mgr, uint64_t now_ms)
{
    for (uint32_t i = 0; i < DRV_MAX_BINDINGS; i++)
    {
        drv_binding_t *b = &mgr->bindings[i];
        if (!b->in_use)
            continue;

        if (b->stopping)
        {
            int exited = 0;
            if (b->driver_pid <= 0)
            {
                exited = 1;
            }
            else if (mgr->ops && mgr->ops->poll_driver_pid)
            {
                int exit_st = 0;
                const int st = mgr->ops->poll_driver_pid(mgr->ops_ctx,
                                                         b->driver_pid,
                                                         &exit_st);
                if (st == SVC_DRV_STATE_EXITED || st == SVC_DRV_STATE_UNKNOWN)
                    exited = 1;
            }

            if (exited)
            {
                b->driver_pid = -1;
                b->owner_gen = 0;
                b->stopping = 0;
                b->term_sent = 0;
                b->kill_sent = 0;
                if (b->flags & DRV_BIND_FLAG_MANUAL)
                {
                    b->bind_state = DRV_BIND_UNBOUND;
                    b->manifest_idx = -1;
                    b->last_error = DRV_ERR_NONE;
                }
                else
                {
                    record_failure_and_backoff(mgr, b, b->last_error
                                                           ? b->last_error
                                                           : DRV_ERR_DRIVER_CRASHED,
                                               now_ms);
                }
                continue;
            }

            if (!b->kill_sent &&
                now_ms >= b->stop_start_ms + DRV_DEFAULT_STOP_TIMEOUT)
            {
                if (mgr->ops && mgr->ops->stop_driver)
                    mgr->ops->stop_driver(mgr->ops_ctx, b->driver_pid, 1);
                b->kill_sent = 1;
            }
            continue;
        }

        if (b->bind_state != DRV_BIND_BINDING && b->bind_state != DRV_BIND_BOUND)
            continue;

        /* Poll PID 1 for driver process exit / crash. */
        if (b->driver_pid > 0 && mgr->ops && mgr->ops->poll_driver_pid)
        {
            int exit_st = 0;
            const int st = mgr->ops->poll_driver_pid(mgr->ops_ctx,
                                                     b->driver_pid, &exit_st);
            if (st == SVC_DRV_STATE_EXITED || st == SVC_DRV_STATE_UNKNOWN)
            {
                const drv_error_t err = (b->bind_state == DRV_BIND_BINDING)
                                            ? DRV_ERR_DRIVER_REJECTED
                                            : DRV_ERR_DRIVER_CRASHED;
                record_failure_and_backoff(mgr, b, err, now_ms);
                mgr->need_resync = 1;
                continue;
            }
        }

        /* Enforce bind timeout while waiting for DRV_OP_BIND_REPORT. */
        if (b->bind_state == DRV_BIND_BINDING)
        {
            uint32_t timeout = DRV_DEFAULT_BIND_TIMEOUT;
            if (b->manifest_idx >= 0 &&
                (uint32_t)b->manifest_idx < mgr->manifest_count)
                timeout = mgr->manifests[b->manifest_idx].bind_timeout_ms;

            if (now_ms >= b->bind_start_ms + timeout)
            {
                b->last_error = DRV_ERR_BIND_TIMEOUT;
                start_stop_driver(mgr, b, now_ms);
            }
        }
    }
}

void drvmgr_step(drvmgr_t *mgr, uint64_t now_ms)
{
    if (!mgr || !mgr->ops)
        return;

    if (!mgr->synced)
        (void)drvmgr_resync(mgr, now_ms);

    /* 1. Drain kernel device events; on -ERANGE force full resync. */
    if (mgr->ops->poll_event)
    {
        for (int iter = 0; iter < 64; iter++)
        {
            mupix_device_event_t ev;
            uint64_t after_seq = mgr->last_seq;
            const int rc = mgr->ops->poll_event(mgr->ops_ctx, &after_seq, &ev);
            if (rc == 0)
            {
                mgr->last_seq = ev.seq;
                handle_device_event(mgr, &ev, now_ms);
                continue;
            }
            if (rc == -ERANGE)
            {
                log_msg(mgr, "device event ring overflow; resyncing device list");
                mgr->need_resync = 1;
                break;
            }
            /* -EAGAIN (up to date) or transient error: stop draining. */
            break;
        }
    }

    if (mgr->need_resync)
        (void)drvmgr_resync(mgr, now_ms);

    /* 2. Check active/stopping driver instances & timeouts. */
    step_active_drivers(mgr, now_ms);

    /* 3. Match and exclusively claim eligible unbound devices. */
    for (uint32_t i = 0; i < DRV_MAX_BINDINGS; i++)
    {
        drv_binding_t *b = &mgr->bindings[i];
        if (!b->in_use)
            continue;
        if (b->bind_state == DRV_BIND_UNBOUND ||
            b->bind_state == DRV_BIND_AMBIGUOUS)
            try_bind_device(mgr, b, now_ms);
    }

    if (mgr->need_resync)
        (void)drvmgr_resync(mgr, now_ms);
}

/* ------------------------------------------------------------------ */
/* Driver bind-report handshake & administrative commands              */
/* ------------------------------------------------------------------ */

int drvmgr_handle_bind_report(drvmgr_t *mgr, uint32_t dev_id, uint32_t dev_gen,
                              uint32_t owner_gen, int caller_pid, int status,
                              uint64_t now_ms)
{
    if (!mgr || dev_id == 0 || dev_gen == 0 || owner_gen == 0)
        return -EINVAL;

    drv_binding_t *b = find_binding_by_id_gen(mgr, dev_id, dev_gen);
    if (!b)
        return -ENODEV;
    if (b->bind_state != DRV_BIND_BINDING || b->stopping ||
        b->owner_gen != owner_gen)
        return -EINVAL;
    if (caller_pid <= 0 || b->driver_pid != caller_pid)
        return -EACCES;

    if (status == 0)
    {
        b->bind_state = DRV_BIND_BOUND;
        b->last_error = DRV_ERR_NONE;
        return 0;
    }

    /* Driver reported an initialization failure: stop it and apply backoff. */
    b->last_error = DRV_ERR_DRIVER_REJECTED;
    start_stop_driver(mgr, b, now_ms);
    return 0;
}

int drvmgr_cmd_unbind(drvmgr_t *mgr, uint32_t dev_id, uint64_t now_ms)
{
    if (!mgr || dev_id == 0)
        return -EINVAL;

    drv_binding_t *b = find_binding_by_id(mgr, dev_id);
    if (!b)
        return -ENOENT;
    if (b->bind_state == DRV_BIND_QUARANTINED)
        return -ENODEV;
    if (b->bind_state == DRV_BIND_KERNEL_OWNED ||
        b->bind_state == DRV_BIND_EXTERNAL_OWNED)
        return -EBUSY;

    b->flags |= DRV_BIND_FLAG_MANUAL;
    b->flags &= ~DRV_BIND_FLAG_BACKOFF;

    if (b->driver_pid > 0)
    {
        start_stop_driver(mgr, b, now_ms);
        return 0;
    }

    b->bind_state = DRV_BIND_UNBOUND;
    b->manifest_idx = -1;
    b->owner_gen = 0;
    b->last_error = DRV_ERR_NONE;
    return 0;
}

int drvmgr_cmd_rebind(drvmgr_t *mgr, uint32_t dev_id, uint64_t now_ms)
{
    if (!mgr || dev_id == 0)
        return -EINVAL;

    drv_binding_t *b = find_binding_by_id(mgr, dev_id);
    if (!b)
        return -ENOENT;
    if (b->bind_state == DRV_BIND_QUARANTINED)
        return -ENODEV;
    if (b->bind_state == DRV_BIND_KERNEL_OWNED ||
        b->bind_state == DRV_BIND_EXTERNAL_OWNED)
        return -EBUSY;
    if (b->bind_state == DRV_BIND_BINDING || b->bind_state == DRV_BIND_BOUND ||
        b->stopping)
        return -EBUSY;

    b->flags &= ~(DRV_BIND_FLAG_MANUAL | DRV_BIND_FLAG_BACKOFF);
    b->restart_hist_count = 0;
    b->last_error = DRV_ERR_NONE;
    b->bind_state = DRV_BIND_UNBOUND;
    try_bind_device(mgr, b, now_ms);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Snapshot & counter queries                                          */
/* ------------------------------------------------------------------ */

uint32_t drvmgr_snapshot_manifests(const drvmgr_t *mgr,
                                   mupix_drv_manifest_info_t *out,
                                   uint32_t max)
{
    uint32_t count = 0;

    if (!mgr || !out || max == 0)
        return 0;

    for (uint32_t i = 0; i < mgr->manifest_count && count < max; i++)
    {
        const drv_manifest_t *m = &mgr->manifests[i];
        mupix_drv_manifest_info_t *dst = &out[count++];
        uint32_t bound = 0;

        for (uint32_t bi = 0; bi < DRV_MAX_BINDINGS; bi++)
        {
            const drv_binding_t *b = &mgr->bindings[bi];
            if (b->in_use && b->manifest_idx == (int32_t)i &&
                (b->bind_state == DRV_BIND_BOUND ||
                 b->bind_state == DRV_BIND_BINDING))
                bound++;
        }

        memset(dst, 0, sizeof(*dst));
        copy_str(dst->name, sizeof(dst->name), m->name);
        copy_str(dst->exec_path, sizeof(dst->exec_path), m->exec_path);
        copy_str(dst->iface, sizeof(dst->iface), m->iface);
        dst->bus_type = m->bus_type;
        dst->transport = m->transport;
        dst->kind = m->kind;
        dst->vendor_id = m->vendor_id;
        dst->device_id = m->device_id;
        dst->class_code = m->class_code;
        dst->class_mask = m->class_mask;
        dst->priority = m->priority;
        dst->sdk_min = m->sdk_min;
        dst->sdk_max = m->sdk_max;
        dst->flags = m->flags;
        dst->bound_count = bound;
    }
    return count;
}

uint32_t drvmgr_snapshot_bindings(const drvmgr_t *mgr,
                                  mupix_drv_binding_info_t *out,
                                  uint32_t max)
{
    uint32_t count = 0;

    if (!mgr || !out || max == 0)
        return 0;

    for (uint32_t i = 0; i < DRV_MAX_BINDINGS && count < max; i++)
    {
        const drv_binding_t *b = &mgr->bindings[i];
        if (!b->in_use)
            continue;

        mupix_drv_binding_info_t *dst = &out[count++];
        memset(dst, 0, sizeof(*dst));
        dst->dev_id = b->dev.dev_id;
        dst->dev_gen = b->dev.dev_gen;
        dst->owner_gen = b->owner_gen ? b->owner_gen : b->dev.owner_gen;
        dst->bus_type = b->dev.bus_type;
        dst->kind = b->dev.kind;
        dst->vendor_id = b->dev.vendor_id;
        dst->device_id = b->dev.device_id;
        dst->class_code = b->dev.class_code;
        dst->bus_addr = b->dev.bus_addr;
        dst->bind_state = (uint32_t)b->bind_state;
        dst->match_tier = (uint32_t)b->match_tier;
        dst->last_error = (uint32_t)b->last_error;
        dst->driver_pid = b->bind_state == DRV_BIND_EXTERNAL_OWNED
                              ? (int32_t)b->dev.owner_pid : b->driver_pid;
        dst->candidate_count = b->candidate_count;
        dst->restarts = b->restarts;
        dst->flags = b->flags;
        copy_str(dst->dev_name, sizeof(dst->dev_name), b->dev.name);
        if (b->manifest_idx >= 0 &&
            (uint32_t)b->manifest_idx < mgr->manifest_count)
            copy_str(dst->driver_name, sizeof(dst->driver_name),
                     mgr->manifests[b->manifest_idx].name);
    }
    return count;
}

void drvmgr_counts(const drvmgr_t *mgr, uint32_t *out_tracked,
                   uint32_t *out_bound)
{
    uint32_t tracked = 0;
    uint32_t bound = 0;

    if (mgr)
    {
        for (uint32_t i = 0; i < DRV_MAX_BINDINGS; i++)
        {
            const drv_binding_t *b = &mgr->bindings[i];
            if (!b->in_use)
                continue;
            tracked++;
            if (b->bind_state == DRV_BIND_BOUND)
                bound++;
        }
    }
    if (out_tracked)
        *out_tracked = tracked;
    if (out_bound)
        *out_bound = bound;
}
