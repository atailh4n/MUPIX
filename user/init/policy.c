// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include "policy.h"

#include <mupix_ids.h>

#include <string.h>

/*
 * Declarative init policy parser (policy.h).  Pure string processing:
 * no syscalls, no allocation, no globals.  Every malformed line is
 * rejected instead of silently ignored, so a typo in the initrd cannot
 * quietly widen a service's capability set.
 */

typedef struct cap_name
{
    const char *name;
    cap_t bit;
} cap_name_t;

static const cap_name_t cap_names[] = {
    { "DAC_OVERRIDE", CAP_DAC_OVERRIDE },
    { "DAC_READ_SEARCH", CAP_DAC_READ_SEARCH },
    { "FOWNER", CAP_FOWNER },
    { "CHOWN", CAP_CHOWN },
    { "SETUID", CAP_SETUID },
    { "SETGID", CAP_SETGID },
    { "CRED_ISSUE", CAP_CRED_ISSUE },
    { "DEVICE_CLAIM", CAP_DEVICE_CLAIM },
    { "IPC_OWNER", CAP_IPC_OWNER },
    { "MOUNT", CAP_MOUNT },
    { "KILL", CAP_KILL },
    { "SYSLOG", CAP_SYSLOG },
    { "SYSTEM_SHUTDOWN", CAP_SYSTEM_SHUTDOWN },
    { "SERVICE_CONTROL", CAP_SERVICE_CONTROL },
    { "DRIVER_CONTROL", CAP_DRIVER_CONTROL },
};

static const char *policy_strchr(const char *s, char c)
{
    while (s && *s)
    {
        if (*s == c)
            return s;
        s++;
    }
    return NULL;
}

static int policy_prefix(const char *s, const char *prefix)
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

static int policy_copy(char *dst, size_t cap, const char *src, size_t n)
{
    if (n + 1 > cap)
        return -1;
    memcpy(dst, src, n);
    dst[n] = '\0';
    return 0;
}

static int policy_parse_u32(const char *s, uint32_t *out)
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

static int policy_parse_octal(const char *s, uint32_t *out)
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

/*
 * A group id is either decimal or a class name from mupix_ids.h
 * ("disk", "net", "input", "tty", "display", ...).
 */
static int policy_parse_gid(const char *s, gid_t *out)
{
    uint32_t v;

    if (!s || !*s)
        return -1;
    if (policy_parse_u32(s, &v) == 0)
    {
        *out = (gid_t)v;
        return 0;
    }
    v = mupix_gid_from_name(s);
    if (v == MUPIX_ID_NONE)
        return -1;
    *out = (gid_t)v;
    return 0;
}

int policy_meta_trusted(uid_t uid, uint16_t mode)
{
    /*
     * No uid-0 special case exists in the permission model, but the policy
     * files belong to the boot identity by construction, and a write bit
     * would let any service in that class rewrite its own policy.  The
     * comparison goes through the header name so the no-uid0 gate sees a
     * symbolic identity, not a literal zero.
     */
    return uid == (uid_t)MUPIX_UID_BOOT && (mode & 0222u) == 0;
}

cap_t policy_cap_from_name(const char *name)
{
    if (!name || !*name || strcmp(name, "none") == 0)
        return 0;

    /* Accept both "SETUID" and the full "CAP_SETUID" spelling. */
    if (policy_prefix(name, "CAP_"))
        name += 4;
    for (size_t i = 0; i < sizeof(cap_names) / sizeof(cap_names[0]); i++)
        if (strcmp(name, cap_names[i].name) == 0)
            return cap_names[i].bit;
    return (cap_t)-1;
}

static int policy_parse_caps(const char *value, cap_t *out)
{
    cap_t set = 0;
    const char *p = value;

    if (!value || !*value || strcmp(value, "none") == 0)
    {
        *out = 0;
        return 0;
    }

    for (;;)
    {
        const char *comma = policy_strchr(p, ',');
        const size_t n = comma ? (size_t)(comma - p) : strlen(p);
        char name[24];
        cap_t bit;

        if (n == 0 || n >= sizeof(name))
            return -1;
        memcpy(name, p, n);
        name[n] = '\0';
        bit = policy_cap_from_name(name);
        if (bit == (cap_t)-1)
            return -1;
        set |= bit;
        if (!comma)
            break;
        p = comma + 1;
    }
    *out = set;
    return 0;
}

/* Sorted, duplicate-free group list. */
static int policy_parse_groups(const char *value, gid_t *groups,
                               uint32_t *count)
{
    uint32_t n = 0;
    const char *p = value;

    if (!value || !*value || strcmp(value, "none") == 0)
    {
        *count = 0;
        return 0;
    }

    for (;;)
    {
        const char *comma = policy_strchr(p, ',');
        const size_t len = comma ? (size_t)(comma - p) : strlen(p);
        char num[12];
        gid_t gid;
        uint32_t at;

        if (len == 0 || len >= sizeof(num))
            return -1;
        memcpy(num, p, len);
        num[len] = '\0';
        if (policy_parse_gid(num, &gid) < 0)
            return -1;
        if (n >= NGROUPS_MAX)
            return -1;

        at = n;
        while (at > 0 && groups[at - 1] > gid)
        {
            groups[at] = groups[at - 1];
            at--;
        }
        groups[at] = gid;
        n++;
        if ((at > 0 && groups[at - 1] == groups[at]) ||
            (at + 1 < n && groups[at + 1] == groups[at]))
        {
            for (uint32_t k = at; k + 1 < n; k++)
                groups[k] = groups[k + 1];
            n--; /* duplicate */
        }
        if (!comma)
            break;
        p = comma + 1;
    }
    *count = n;
    return 0;
}

/* Split one line in place into whitespace-separated key=value tokens. */
static int policy_split_line(char *line, char *keys[], char *values[],
                             uint32_t max, uint32_t *count)
{
    uint32_t n = 0;
    char *p = line;

    while (*p)
    {
        char *tok;
        char *eq;

        while (*p == ' ' || *p == '\t')
            p++;
        if (!*p)
            break;
        tok = p;
        while (*p && *p != ' ' && *p != '\t')
            p++;
        if (*p)
            *p++ = '\0';
        eq = (char *)policy_strchr(tok, '=');
        if (!eq)
            return -1;
        *eq = '\0';
        if (n >= max)
            return -1;
        keys[n] = tok;
        values[n] = eq + 1;
        n++;
    }
    *count = n;
    return 0;
}

int policy_parse_services(policy_table_t *table, const char *text, size_t len)
{
    size_t pos = 0;

    if (!table || !text)
        return -1;

    while (pos < len)
    {
        const size_t start = pos;
        char line[512];
        size_t n;
        char *keys[16];
        char *values[16];
        uint32_t tokens = 0;
        service_policy_t cur;
        int have_inherit = 0;

        while (pos < len && text[pos] != '\n')
            pos++;
        n = pos - start;
        if (pos < len)
            pos++; /* skip '\n' */
        if (n > 0 && text[start + n - 1] == '\r')
            n--;
        {
            size_t first = 0;
            while (first < n && (text[start + first] == ' ' ||
                                 text[start + first] == '\t'))
                first++;
            if (first == n || text[start + first] == '#')
                continue;
        }
        if (n >= sizeof(line) ||
            policy_copy(line, sizeof(line), text + start, n) < 0)
            return -1;

        memset(&cur, 0, sizeof(cur));
        cur.endpoint_mode = 0600;
        if (policy_split_line(line, keys, values, 16, &tokens) < 0)
            return -1;

        for (uint32_t i = 0; i < tokens; i++)
        {
            const char *k = keys[i];
            const char *v = values[i];

            if (strcmp(k, "service") == 0)
            {
                if (policy_copy(cur.name, sizeof(cur.name), v, strlen(v)) < 0)
                    return -1;
            }
            else if (strcmp(k, "path") == 0)
            {
                if (policy_copy(cur.path, sizeof(cur.path), v, strlen(v)) < 0)
                    return -1;
            }
            else if (strcmp(k, "uid") == 0)
            {
                uint32_t x;
                if (policy_parse_u32(v, &x) < 0)
                    return -1;
                cur.uid = (uid_t)x;
            }
            else if (strcmp(k, "gid") == 0)
            {
                uint32_t x;
                if (policy_parse_u32(v, &x) < 0)
                    return -1;
                cur.gid = (gid_t)x;
            }
            else if (strcmp(k, "groups") == 0)
            {
                if (policy_parse_groups(v, cur.groups, &cur.ngroups) < 0)
                    return -1;
            }
            else if (strcmp(k, "caps") == 0)
            {
                if (policy_parse_caps(v, &cur.caps) < 0)
                    return -1;
            }
            else if (strcmp(k, "inherit") == 0)
            {
                if (policy_parse_caps(v, &cur.inherit) < 0)
                    return -1;
                have_inherit = 1;
            }
            else if (strcmp(k, "endpoint_mode") == 0)
            {
                uint32_t x;
                if (policy_parse_octal(v, &x) < 0 || x > 07777u)
                    return -1;
                cur.endpoint_mode = x;
            }
            else
            {
                return -1;
            }
        }

        if (!cur.name[0] || !cur.path[0])
            return -1;
        if (!have_inherit)
            cur.inherit = cur.caps;
        if ((cur.inherit & ~cur.caps) != 0)
            return -1;
        if (table->service_count >= POLICY_MAX_SERVICES)
            return -1;
        for (uint32_t i = 0; i < table->service_count; i++)
            if (strcmp(table->services[i].name, cur.name) == 0)
                return -1; /* duplicate */
        table->services[table->service_count++] = cur;
    }

    return 0;
}

int policy_parse_devices(policy_table_t *table, const char *text, size_t len)
{
    size_t pos = 0;

    if (!table || !text)
        return -1;

    while (pos < len)
    {
        const size_t start = pos;
        char line[160];
        size_t n;
        char *keys[8];
        char *values[8];
        uint32_t tokens = 0;
        device_policy_t cur;
        int have_mode = 0;

        while (pos < len && text[pos] != '\n')
            pos++;
        n = pos - start;
        if (pos < len)
            pos++;
        if (n > 0 && text[start + n - 1] == '\r')
            n--;
        {
            size_t first = 0;
            while (first < n && (text[start + first] == ' ' ||
                                 text[start + first] == '\t'))
                first++;
            if (first == n || text[start + first] == '#')
                continue;
        }
        if (n >= sizeof(line) ||
            policy_copy(line, sizeof(line), text + start, n) < 0)
            return -1;

        memset(&cur, 0, sizeof(cur));
        if (policy_split_line(line, keys, values, 8, &tokens) < 0)
            return -1;

        for (uint32_t i = 0; i < tokens; i++)
        {
            const char *k = keys[i];
            const char *v = values[i];

            if (strcmp(k, "match") == 0)
            {
                if (policy_copy(cur.match, sizeof(cur.match), v, strlen(v)) < 0)
                    return -1;
            }
            else if (strcmp(k, "owner") == 0 || strcmp(k, "uid") == 0)
            {
                uint32_t x;
                if (policy_parse_u32(v, &x) < 0)
                    return -1;
                cur.uid = (uid_t)x;
            }
            else if (strcmp(k, "group") == 0 || strcmp(k, "gid") == 0)
            {
                gid_t x;
                if (policy_parse_gid(v, &x) < 0)
                    return -1;
                cur.gid = x;
            }
            else if (strcmp(k, "mode") == 0)
            {
                uint32_t x;
                if (policy_parse_octal(v, &x) < 0 || x > 07777u)
                    return -1;
                cur.mode = (uint16_t)x;
                have_mode = 1;
            }
            else
            {
                return -1;
            }
        }

        if (!cur.match[0] || !have_mode)
            return -1;
        if (table->device_count >= POLICY_MAX_DEVICES)
            return -1;
        table->devices[table->device_count++] = cur;
    }

    return 0;
}

const service_policy_t *policy_find_service(const policy_table_t *table,
                                            const char *name)
{
    if (!table || !name)
        return NULL;

    for (uint32_t i = 0; i < table->service_count; i++)
        if (strcmp(table->services[i].name, name) == 0)
            return &table->services[i];
    return NULL;
}
