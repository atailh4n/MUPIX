// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/mount/mount.c - mount and bind filesystems (task 02 V4).
 *
 *   mount                          list the mount table
 *   mount <source> <target> [fstype] [flags]
 *   mount --bind <source> <target> [flags]
 *   mount -t userfs <ep-fd> <target> [uid] [gid] [fmask] [dmask]
 *
 * flags is a comma list of ro,nosuid,nodev,noexec.  Needs CAP_MOUNT.
 */
#include <errno.h>
#include <mount.h>
#include <query.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int token_eq(const char *s, size_t n, const char *lit)
{
    return strlen(lit) == n && memcmp(s, lit, n) == 0;
}

static uint32_t parse_flags(const char *s)
{
    uint32_t flags = 0;

    while (s && *s)
    {
        const char *end = s;
        size_t n;

        while (*end && *end != ',')
            end++;
        n = (size_t)(end - s);

        if (token_eq(s, n, "ro"))
            flags |= MS_RDONLY;
        else if (token_eq(s, n, "nosuid"))
            flags |= MS_NOSUID;
        else if (token_eq(s, n, "nodev"))
            flags |= MS_NODEV;
        else if (token_eq(s, n, "noexec"))
            flags |= MS_NOEXEC;
        else if (n != 0)
        {
            char tmp[32];

            if (n >= sizeof(tmp))
                n = sizeof(tmp) - 1;
            memcpy(tmp, s, n);
            tmp[n] = '\0';
            printf("mount: ignoring unknown flag '%s'\n", tmp);
        }
        s = *end ? end + 1 : NULL;
    }
    return flags;
}

static uint32_t parse_num(const char *s, int base)
{
    uint32_t v = 0;

    if (!s)
        return 0;
    while (*s == ' ')
        s++;
    if (base == 10 && *s == '0' && (s[1] == 'x' || s[1] == 'X'))
        base = 16;
    for (;; s++)
    {
        uint32_t d;
        if (*s >= '0' && *s <= '9')
            d = (uint32_t)(*s - '0');
        else if (base == 16 && *s >= 'a' && *s <= 'f')
            d = (uint32_t)(*s - 'a') + 10;
        else if (base == 16 && *s >= 'A' && *s <= 'F')
            d = (uint32_t)(*s - 'A') + 10;
        else
            break;
        if (d >= (uint32_t)base)
            break;
        v = v * (uint32_t)base + d;
    }
    return v;
}

static void print_flags(uint32_t flags)
{
    char out[32];
    size_t pos = 0;

    static const struct { uint32_t bit; const char *name; } names[] = {
        { MS_RDONLY, "ro" },   { MS_NOSUID, "nosuid" },
        { MS_NODEV, "nodev" }, { MS_NOEXEC, "noexec" },
    };

    out[0] = '\0';
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
    {
        size_t n;
        if (!(flags & names[i].bit))
            continue;
        n = strlen(names[i].name);
        if (pos + n + 2 >= sizeof(out))
            break;
        if (pos)
            out[pos++] = ',';
        memcpy(out + pos, names[i].name, n);
        pos += n;
        out[pos] = '\0';
    }
    printf("%s", pos ? out : "-");
}

static int list_mounts(void)
{
    _Alignas(8) uint8_t buf[sizeof(query_list_hdr_t) +
                8 * sizeof(query_mount_info_t)];
    query_list_hdr_t hdr;
    uint32_t index = 0;

    printf("TARGET  TYPE  FLAGS  SOURCE\n");
    for (;;)
    {
        const query_mount_info_t *recs;
        int n;

        memset(&hdr, 0, sizeof(hdr));
        hdr.index = index;
        memcpy(buf, &hdr, sizeof(hdr));
        n = sys_query(SYS_QUERY_ALL, QUERY_MOUNT_LIST, buf, sizeof(buf));
        if (n < 0)
        {
            printf("mount: cannot list mounts: %d\n", n);
            return 1;
        }
        memcpy(&hdr, buf, sizeof(hdr));
        recs = (const query_mount_info_t *)(buf + sizeof(hdr));
        for (uint32_t i = 0; i < hdr.count; i++)
        {
            printf("%s  %s  ", recs[i].target, recs[i].fstype);
            print_flags(recs[i].flags);
            printf("  %s\n", recs[i].source);
        }
        index += hdr.count;
        if (hdr.count == 0 || index >= hdr.total)
            break;
    }
    return 0;
}

int main(int argc, char **argv)
{
    int idx = 1;
    int bind = 0;
    const char *fstype = NULL;
    const char *source;
    const char *target;
    uint32_t flags;

    if (argc == 1)
        return list_mounts();

    if (strcmp(argv[idx], "--bind") == 0)
    {
        bind = 1;
        idx++;
    }
    else if (strcmp(argv[idx], "-t") == 0 && idx + 1 < argc)
    {
        fstype = argv[idx + 1];
        idx += 2;
    }

    if (idx >= argc)
    {
        printf("mount: missing source/target\n");
        return 2;
    }
    source = argv[idx++];
    if (idx >= argc)
    {
        printf("mount: missing target\n");
        return 2;
    }
    target = argv[idx++];

    if (bind)
    {
        flags = parse_flags(idx < argc ? argv[idx] : "") | MS_BIND;
        if (mount(source, target, NULL, flags, NULL) < 0)
        {
            printf("mount: bind %s on %s (errno %d)\n", source, target,
                   errno);
            return 1;
        }
        return 0;
    }

    if (!fstype && idx < argc)
        fstype = argv[idx++];
    flags = parse_flags(idx < argc ? argv[idx] : "");

    if (fstype && strcmp(fstype, "userfs") == 0)
    {
        mount_userfs_data_t data;
        uint32_t v[4] = { 0, 0, 0133, 0022 };

        for (int i = 0; i < 4 && idx < argc; i++)
            v[i] = parse_num(argv[idx++], i >= 2 ? 8 : 10);
        memset(&data, 0, sizeof(data));
        data.ep_handle = (int32_t)parse_num(source, 10);
        data.uid = v[0];
        data.gid = v[1];
        data.fmask = (uint16_t)v[2];
        data.dmask = (uint16_t)v[3];
        if (mount(source, target, "userfs", flags, &data) < 0)
        {
            printf("mount: userfs on %s (errno %d)\n", target, errno);
            return 1;
        }
        return 0;
    }

    if (mount(source, target, fstype, flags, NULL) < 0)
    {
        printf("mount: %s on %s (errno %d)\n", source, target, errno);
        return 1;
    }
    return 0;
}
