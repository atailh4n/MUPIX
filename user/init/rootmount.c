// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/init/rootmount.c - root/usb selection from PID 1's boot arguments.
 *
 * The parsing, flag and matching helpers are pure and compiled into the
 * host test.  The runtime state machine (rootmount_step) talks to the
 * block and filesystem servers and is compiled out of the host test.
 */
#include "rootmount.h"

#include <stdio.h>
#include <string.h>

#ifndef ROOTMOUNT_HOST_TEST
#include <blockclient.h>
#include <errno.h>
#include <fsclient.h>
#include <unistd.h>
#endif

/* No allocation helpers beyond the libc; small local copies are fine. */
static int starts_with(const char *s, const char *prefix)
{
    while (*prefix)
    {
        if (*s != *prefix)
            return 0;
        s++;
        prefix++;
    }
    return 1;
}

static void copy_text(char *dst, size_t cap, const char *src)
{
    size_t n = 0;

    if (!dst || cap == 0)
        return;
    while (src && src[n] && n + 1 < cap)
    {
        dst[n] = src[n];
        n++;
    }
    dst[n] = '\0';
}

static char lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static int text_eq_nocase(const char *a, const char *b)
{
    while (*a && *b)
    {
        if (lower(*a) != lower(*b))
            return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static int parse_u32(const char *s, uint32_t *out)
{
    uint32_t v = 0;

    if (!s || !*s)
        return -1;
    for (; *s; s++)
    {
        if (*s < '0' || *s > '9')
            return -1;
        v = v * 10u + (uint32_t)(*s - '0');
    }
    *out = v;
    return 0;
}

static int parse_octal(const char *s, uint32_t *out)
{
    uint32_t v = 0;

    if (!s || !*s)
        return -1;
    for (; *s; s++)
    {
        if (*s < '0' || *s > '7')
            return -1;
        v = v * 8u + (uint32_t)(*s - '0');
    }
    *out = v;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Parsing                                                             */
/* ------------------------------------------------------------------ */

void rm_parse_flags(const char *text, rm_flags_t *out)
{
    if (!out)
        return;

    const uint16_t fmask = out->fmask;
    const uint16_t dmask = out->dmask;

    memset(out, 0, sizeof(*out));
    out->fmask = fmask ? fmask : 0133;
    out->dmask = dmask ? dmask : 0022;
    if (!text)
        return;
    out->given = 1;
    copy_text(out->text, sizeof(out->text), text);

    const char *p = text;
    while (*p)
    {
        const char *start = p;
        char tok[64];
        size_t len;
        const char *value = NULL;

        while (*p && *p != ',')
            p++;
        len = (size_t)(p - start);
        if (*p == ',')
            p++;

        if (len == 0 || len >= sizeof(tok))
        {
            out->bad = 1;
            continue;
        }
        for (size_t i = 0; i < len; i++)
            tok[i] = start[i];
        tok[len] = '\0';

        for (size_t i = 0; i < len; i++)
        {
            if (tok[i] == '=')
            {
                tok[i] = '\0';
                value = tok + i + 1;
                break;
            }
        }
        uint32_t num = 0;

        if (strcmp(tok, "ro") == 0)
        {
            out->mount_flags |= MS_RDONLY;
            out->ro_explicit = 1;
            out->rw_explicit = 0;
        }
        else if (strcmp(tok, "rw") == 0)
        {
            out->mount_flags &= ~(uint32_t)MS_RDONLY;
            out->rw_explicit = 1;
            out->ro_explicit = 0;
        }
        else if (strcmp(tok, "nosuid") == 0)
            out->mount_flags |= MS_NOSUID;
        else if (strcmp(tok, "suid") == 0)
            out->mount_flags &= ~(uint32_t)MS_NOSUID;
        else if (strcmp(tok, "noexec") == 0)
            out->mount_flags |= MS_NOEXEC;
        else if (strcmp(tok, "exec") == 0)
            out->mount_flags &= ~(uint32_t)MS_NOEXEC;
        else if (strcmp(tok, "nodev") == 0)
            out->mount_flags |= MS_NODEV;
        else if (strcmp(tok, "dev") == 0)
            out->mount_flags &= ~(uint32_t)MS_NODEV;
        else if (strcmp(tok, "uid") == 0 && value && parse_u32(value, &num) == 0)
            out->uid = num;
        else if (strcmp(tok, "gid") == 0 && value && parse_u32(value, &num) == 0)
            out->gid = num;
        else if (strcmp(tok, "fmask") == 0 && value &&
                 parse_octal(value, &num) == 0 && num <= 0777u)
            out->fmask = (uint16_t)num;
        else if (strcmp(tok, "dmask") == 0 && value &&
                 parse_octal(value, &num) == 0 && num <= 0777u)
            out->dmask = (uint16_t)num;
        else
            out->bad = 1;
    }
}

static void root_spec_set(rm_root_spec_t *spec, const char *value)
{
    if (!spec)
        return;

    spec->given = 1;
    copy_text(spec->raw, sizeof(spec->raw), value ? value : "");
    spec->value[0] = '\0';

    if (!value || !value[0] || strcmp(value, "ramfs") == 0)
    {
        spec->kind = RM_ROOT_RAMFS;
    }
    else if (starts_with(value, "UUID="))
    {
        spec->kind = RM_ROOT_UUID;
        copy_text(spec->value, sizeof(spec->value), value + 5);
    }
    else if (starts_with(value, "PARTUUID="))
    {
        spec->kind = RM_ROOT_PARTUUID;
        copy_text(spec->value, sizeof(spec->value), value + 9);
    }
    else if (starts_with(value, "/dev/"))
    {
        spec->kind = RM_ROOT_DEV;
        copy_text(spec->value, sizeof(spec->value), value + 5);
    }
    else
    {
        spec->kind = RM_ROOT_BAD;
    }
}

void rootmount_parse(rootmount_t *rm, int argc, char *const argv[])
{
    if (!rm)
        return;

    memset(rm, 0, sizeof(*rm));
    rm->root.kind = RM_ROOT_RAMFS;
    rm->rootdelay = 5;
    rm->root_flags.fmask = 0133;
    rm->root_flags.dmask = 0022;
    rm->usr_flags.fmask = 0133;
    rm->usr_flags.dmask = 0022;

    for (int i = 1; i < argc; i++)
    {
        const char *arg = argv[i];
        const char *eq = arg;
        char key[32];
        size_t key_len;

        if (!arg)
            continue;
        while (*eq && *eq != '=')
            eq++;
        key_len = (size_t)(eq - arg);
        if (key_len == 0 || key_len >= sizeof(key))
            continue;
        memcpy(key, arg, key_len);
        key[key_len] = '\0';
        const char *value = *eq ? eq + 1 : "";

        if (strcmp(key, "root") == 0)
            root_spec_set(&rm->root, value);
        else if (strcmp(key, "usr") == 0)
            root_spec_set(&rm->usr, value);
        else if (strcmp(key, "rootflags") == 0)
            rm_parse_flags(value, &rm->root_flags);
        else if (strcmp(key, "usrflags") == 0)
            rm_parse_flags(value, &rm->usr_flags);
        else if (strcmp(key, "rootdelay") == 0)
        {
            uint32_t delay = 5;

            if (parse_u32(value, &delay) == 0)
                rm->rootdelay = delay > 30u ? 30u : delay;
        }
        /* Unknown keys grant nothing and are ignored here (plan B2/B4). */
    }
}

void rootmount_defaults(rootmount_t *rm)
{
    if (!rm)
        return;

    if (rm->root.kind == RM_ROOT_RAMFS)
    {
        /* B8: rootflags do not apply to the initrd; behaviour is rw nosuid. */
        rm->root_flags_ignored = rm->root_flags.given ? 1 : 0;
        rm->root_flags.mount_flags = MS_NOSUID;
    }
    else
    {
        if (!rm->root_flags.ro_explicit && !rm->root_flags.rw_explicit)
            rm->root_flags.mount_flags |= MS_RDONLY;
        rm->root_flags.mount_flags |= MS_NOSUID;
    }

    if (rm->usr.given)
    {
        if (!rm->usr_flags.ro_explicit && !rm->usr_flags.rw_explicit)
            rm->usr_flags.mount_flags |= MS_RDONLY;
        rm->usr_flags.mount_flags |= MS_NOSUID;
    }
}

int rootmount_wants_disk(const rootmount_t *rm)
{
    if (!rm)
        return 0;
    return rm->root.given && rm->root.kind != RM_ROOT_RAMFS &&
           rm->root.kind != RM_ROOT_BAD;
}

int rootmount_uses_volumes(const rootmount_t *rm)
{
    if (!rm)
        return 0;
    /* A malformed root= is reported immediately: leave the profile alone. */
    if (rm->root.given && rm->root.kind == RM_ROOT_BAD)
        return 0;
    return rootmount_wants_disk(rm) || rm->usr.given;
}

/* ------------------------------------------------------------------ */
/* Matching and formatting                                             */
/* ------------------------------------------------------------------ */

void rm_serial_text(uint32_t serial, char out[10])
{
    fs_volume_serial_text(serial, out);
}

int rm_guid_text(const uint8_t guid[16], char *out, size_t cap)
{
    static const uint8_t order[16] = {
        3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15,
    };
    static const uint8_t dash_after[16] = {
        0, 0, 0, 1, 0, 1, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0,
    };
    static const char hex[] = "0123456789abcdef";
    size_t pos = 0;

    if (!guid || !out || cap < 37)
        return -1;
    for (size_t i = 0; i < 16; i++)
    {
        const uint8_t byte = guid[order[i]];

        out[pos++] = hex[byte >> 4];
        out[pos++] = hex[byte & 0x0F];
        if (dash_after[i])
            out[pos++] = '-';
    }
    out[pos] = '\0';
    return (int)pos;
}

int rm_partuuid_text(const fs_volume_rep_t *rep, char *out, size_t cap)
{
    int has_guid = 0;

    if (!rep || !out)
        return -1;
    for (size_t i = 0; i < 16; i++)
    {
        if (rep->part_guid[i])
            has_guid = 1;
    }
    if (has_guid)
        return rm_guid_text(rep->part_guid, out, cap);

    /* MBR: <disk signature 8 hex>-<partition slot 2 hex>. */
    if (rep->part_index < 1 || rep->part_index > 4 || cap < 12)
        return -1;

    static const char hex[] = "0123456789abcdef";
    const uint32_t sig = rep->disk_signature;

    for (int i = 0; i < 8; i++)
        out[i] = hex[(sig >> (28 - i * 4)) & 0xFu];
    out[8] = '-';
    out[9] = hex[(rep->part_index >> 4) & 0xFu];
    out[10] = hex[rep->part_index & 0xFu];
    out[11] = '\0';
    return 11;
}

int rootmount_matches(const rm_root_spec_t *spec, const char *dev_name,
                      const fs_volume_rep_t *rep)
{
    if (!spec || !rep)
        return 0;

    switch (spec->kind)
    {
    case RM_ROOT_DEV:
        return dev_name && strcmp(spec->value, dev_name) == 0;

    case RM_ROOT_UUID:
    {
        char text[10];

        rm_serial_text(rep->volume_id, text);
        return text_eq_nocase(text, spec->value);
    }

    case RM_ROOT_PARTUUID:
    {
        char text[40];

        if (rm_partuuid_text(rep, text, sizeof(text)) < 0)
            return 0;
        return text_eq_nocase(text, spec->value);
    }

    default:
        return 0;
    }
}

void rm_fill_mount_data(const rm_flags_t *flags, mount_userfs_data_t *data)
{
    if (!data)
        return;
    memset(data, 0, sizeof(*data));
    data->ep_handle = -1;
    if (!flags)
        return;
    data->uid = flags->uid;
    data->gid = flags->gid;
    data->fmask = flags->fmask;
    data->dmask = flags->dmask;
}

#ifndef ROOTMOUNT_HOST_TEST
/* ------------------------------------------------------------------ */
/* Runtime state machine                                               */
/* ------------------------------------------------------------------ */

enum
{
    RM_RC_OK = 0,
    RM_RC_NOTFOUND,
    RM_RC_AMBIGUOUS,
    RM_RC_BADFLAGS,
    RM_RC_PROBE,
    RM_RC_READONLY,
};

#define RM_PH_ROOT 0
#define RM_PH_USR  1
#define RM_PH_DONE 2

static const char *rm_code_text(int code)
{
    switch (code)
    {
    case RM_RC_NOTFOUND:  return RM_E_NOTFOUND;
    case RM_RC_AMBIGUOUS: return RM_E_AMBIGUOUS;
    case RM_RC_BADFLAGS:  return RM_E_BADFLAGS;
    case RM_RC_PROBE:     return RM_E_PROBE;
    case RM_RC_READONLY:  return RM_E_READONLY;
    default:              return RM_E_PROBE;
    }
}

static const char *phase_what(const rootmount_t *rm)
{
    return rm->phase == RM_PH_USR ? "usr" : "root";
}

static const rm_root_spec_t *phase_spec(const rootmount_t *rm)
{
    return rm->phase == RM_PH_USR ? &rm->usr : &rm->root;
}

static rm_flags_t *phase_flags(rootmount_t *rm)
{
    return rm->phase == RM_PH_USR ? &rm->usr_flags : &rm->root_flags;
}

static void rm_finish(rootmount_t *rm, const rm_actions_t *act,
                      const char *code)
{
    if (act && act->diag)
        act->diag(act->ctx, phase_what(rm), phase_spec(rm)->raw, code);
    rm->phase = RM_PH_DONE;
}

/*
 * One resolution attempt: list the block server's devices, probe each one
 * for FAT32 and match the spec.  Returns RM_RC_* and, on success, the
 * volume id of the opened volume.
 */
static int rm_resolve(rootmount_t *rm, const rm_runtime_t *rt,
                      uint32_t *volume_id)
{
    blk_list_t list;
    block_client_t bc;
    fs_client_t fc;
    const rm_root_spec_t *spec = phase_spec(rm);
    const rm_flags_t *fl = phase_flags(rm);
    const char *block_name = rt->block_name ? rt->block_name : "block";
    uint32_t matched_index = 0;
    uint32_t matches = 0;
    uint32_t probes = 0;
    uint32_t probe_fail = 0;

    if (spec->kind == RM_ROOT_BAD)
        return RM_RC_BADFLAGS;

    if (block_client_init(&bc, rt->block_ep) < 0)
        return RM_RC_PROBE;
    const int list_rc = block_client_list(&bc, &list);
    block_client_close(&bc);
    if (list_rc < 0)
        return RM_RC_PROBE;

    if (fs_client_init(&fc, rt->fs_ep) < 0)
        return RM_RC_PROBE;

    uint32_t count = list.count;
    if (count > BLK_LIST_MAX)
        count = BLK_LIST_MAX;

    for (uint32_t i = 0; i < count; i++)
    {
        const blk_dev_info_t *e = &list.entries[i];
        fs_volume_rep_t rep;

        if (fs_client_probe_volume(&fc, block_name, e->index, &rep) < 0)
        {
            probe_fail++;
            continue;
        }
        probes++;
        if (rootmount_matches(spec, e->dev, &rep))
        {
            matches++;
            matched_index = e->index;
        }
    }

    if (matches > 1)
    {
        fs_client_destroy(&fc);
        return RM_RC_AMBIGUOUS;
    }
    if (matches == 0)
    {
        fs_client_destroy(&fc);
        return (probes == 0 && probe_fail > 0) ? RM_RC_PROBE : RM_RC_NOTFOUND;
    }

    uint32_t id = 0;
    const int open_rc = fs_client_open_volume(
        &fc, block_name, matched_index, fl->uid, fl->gid, fl->fmask,
        fl->dmask, fl->mount_flags, &id);
    fs_client_destroy(&fc);
    if (open_rc < 0)
        return errno == EROFS ? RM_RC_READONLY : RM_RC_PROBE;
    *volume_id = id;
    return RM_RC_OK;
}

static int rm_mount_root(rootmount_t *rm, const rm_runtime_t *rt,
                         uint32_t volume_id)
{
    mount_userfs_data_t data;
    rm_flags_t *fl = phase_flags(rm);

    (void)volume_id;

    rm_fill_mount_data(fl, &data);
    data.ep_handle = rt->fs_ep;
    data.volume_id = volume_id;

    if (mount("userfs", "/.newroot", "userfs", fl->mount_flags, &data) < 0)
        return -1;
    if (root_switch("/.newroot") < 0)
        return -1;
    if (chdir("/") < 0)
        return -1;
    return 0;
}

static int rm_mount_usr(rootmount_t *rm, const rm_runtime_t *rt,
                        uint32_t volume_id)
{
    mount_userfs_data_t data;
    rm_flags_t *fl = phase_flags(rm);

    (void)volume_id;

    rm_fill_mount_data(fl, &data);
    data.ep_handle = rt->fs_ep;
    data.volume_id = volume_id;

    if (mount("userfs", "/usr", "userfs", fl->mount_flags, &data) < 0)
        return -1;
    return 0;
}

int rootmount_step(rootmount_t *rm, const rm_runtime_t *rt,
                   const rm_actions_t *act)
{
    if (!rm || !rt || !act)
        return 1;
    if (rm->phase == RM_PH_DONE)
        return 1;

    /* ramfs root: the initrd stays, rootflags are not applied (B8). */
    if (rm->phase == RM_PH_ROOT && rm->root.kind == RM_ROOT_RAMFS)
    {
        if (rm->root_flags_ignored && act->note)
            act->note(act->ctx, "root=ramfs: rootflags ignored");
        rm->phase = rm->usr.given ? RM_PH_USR : RM_PH_DONE;
        rm->deadline_set = 0;
        if (rm->phase == RM_PH_DONE)
            return 1;
    }

    /* A malformed selector is deterministic: report it before waiting. */
    if (phase_spec(rm)->kind == RM_ROOT_BAD)
    {
        rm_finish(rm, act, RM_E_BADFLAGS);
        return 1;
    }

    if (!rm->deadline_set)
    {
        rm->deadline_ms = rt->now_ms + (uint64_t)rm->rootdelay * 1000u;
        rm->deadline_set = 1;
        rm->attempts = 0;
    }

    /* Wait for the block and filesystem services, bounded by rootdelay. */
    if (rt->block_ep < 0 || rt->fs_ep < 0)
    {
        if (rt->now_ms >= rm->deadline_ms)
        {
            rm_finish(rm, act, RM_E_TIMEOUT);
            return 1;
        }
        return 0;
    }

    rm->attempts++;

    uint32_t volume_id = 0;
    const int code = rm_resolve(rm, rt, &volume_id);

    if (code == RM_RC_OK)
    {
        const int rc = rm->phase == RM_PH_ROOT
                           ? rm_mount_root(rm, rt, volume_id)
                           : rm_mount_usr(rm, rt, volume_id);

        if (rc != 0)
        {
            rm_finish(rm, act, RM_E_SWITCH);
            return 1;
        }
        if (act->note)
            act->note(act->ctx, rm->phase == RM_PH_ROOT
                                    ? "root switched to the selected volume"
                                    : "usr mounted over /usr");
        rm->phase = rm->phase == RM_PH_ROOT
                        ? (rm->usr.given ? RM_PH_USR : RM_PH_DONE)
                        : RM_PH_DONE;
        rm->deadline_set = 0;
        return rm->phase == RM_PH_DONE;
    }

    if (code == RM_RC_NOTFOUND || code == RM_RC_PROBE)
    {
        if (rt->now_ms >= rm->deadline_ms)
        {
            rm_finish(rm, act, rm_code_text(code));
            return 1;
        }
        return 0; /* retry in 100 ms from the main loop */
    }

    rm_finish(rm, act, rm_code_text(code));
    return 1;
}
#endif /* !ROOTMOUNT_HOST_TEST */
