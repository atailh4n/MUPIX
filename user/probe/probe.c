// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/probe/probe.c - Inspect and control kernel probe points.
 *
 *   probe list
 *   probe on  <id|name>
 *   probe off <id|name>
 *   probe read
 *   probe clear
 *
 * The kernel side is kernel/debug/probe.c; it exists only in the debug
 * profile (CONFIG_PROBES).  A normal kernel answers -ENOSYS.
 */
#include <probe.h>

#include <stdio.h>
#include <string.h>

#define PROBE_ROWS 64

static void usage(void)
{
    printf("usage: probe list | on <id|name> | off <id|name> | read | clear\n");
}

static int parse_id(const char *s)
{
    int value = 0;

    if (!s || !*s)
        return -1;
    for (const char *p = s; *p; p++)
    {
        if (*p < '0' || *p > '9')
            return -1;
        value = value * 10 + (*p - '0');
    }
    return value;
}

static int resolve(const char *s)
{
    const int id = parse_id(s);
    if (id >= 0)
        return id;

    mupix_probe_info_t info[PROBE_ROWS];
    const int n = probe_list(info, PROBE_ROWS);
    if (n < 0)
        return -1;
    for (int i = 0; i < n; i++)
    {
        if (strcmp(info[i].name, s) == 0)
            return (int)info[i].id;
    }
    return -1;
}

static int command_list(void)
{
    mupix_probe_info_t info[PROBE_ROWS];
    const int n = probe_list(info, PROBE_ROWS);

    if (n < 0)
    {
        printf("probe: list failed (errno %d)\n", n);
        return 1;
    }
    printf("ID STATE COUNT NAME\n");
    for (int i = 0; i < n; i++)
    {
        printf("%u  %s  %u  %s\n", (unsigned)info[i].id,
               info[i].enabled ? "on " : "off",
               (unsigned)info[i].count, info[i].name);
    }
    return 0;
}

static int command_toggle(const char *name, int enabled)
{
    const int id = resolve(name);
    if (id < 0)
    {
        printf("probe: unknown probe '%s'\n", name);
        return 1;
    }
    if (probe_set((uint32_t)id, enabled) < 0)
    {
        printf("probe: set failed\n");
        return 1;
    }
    printf("probe %u %s\n", (unsigned)id, enabled ? "on" : "off");
    return 0;
}

static int command_read(void)
{
    mupix_probe_event_t events[PROBE_ROWS];
    const int n = probe_read(events, PROBE_ROWS);

    if (n < 0)
    {
        printf("probe: read failed\n");
        return 1;
    }
    for (int i = 0; i < n; i++)
    {
        printf("[%x%08x] cpu=%u id=%u arg=%x%08x\n",
               (unsigned)(events[i].timestamp_ns >> 32),
               (unsigned)events[i].timestamp_ns,
               (unsigned)events[i].cpu, (unsigned)events[i].id,
               (unsigned)(events[i].arg >> 32), (unsigned)events[i].arg);
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2)
    {
        usage();
        return 1;
    }
    if (strcmp(argv[1], "list") == 0)
        return command_list();
    if (strcmp(argv[1], "read") == 0)
        return command_read();
    if (strcmp(argv[1], "clear") == 0)
        return probe_clear() < 0 ? 1 : 0;
    if (strcmp(argv[1], "on") == 0 && argc >= 3)
        return command_toggle(argv[2], 1);
    if (strcmp(argv[1], "off") == 0 && argc >= 3)
        return command_toggle(argv[2], 0);

    usage();
    return 1;
}
