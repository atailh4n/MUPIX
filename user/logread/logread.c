// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/logread/logread.c - filtered read of the central log (plan 00 L4).
 *
 * Pull-based (there is no -f/follow): one LOG_QUERY pagination over the
 * logd ring with severity/component/pid/event filters.
 *
 *   logread [-s SEV] [-c COMPONENT] [-p PID] [-e EVENT] [-n COUNT]
 */
#include <errno.h>
#include <log.h>
#include <log_client.h>
#include <log_proto.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/*
 * Filters map straight onto log_filter_t; the loop pages through the ring
 * until the result set ends or -n records have been printed.
 */

static char g_page[64 * 1024];
static char g_text[LOG_MSG_MAX + 160];

static void usage(void)
{
    printf("usage: logread [-s SEV] [-c COMPONENT] [-p PID] [-e EVENT] "
           "[-n COUNT]\n");
}

static int parse_u32(const char *s, uint32_t *out)
{
    uint32_t v = 0;
    int base = 10;
    int any = 0;

    if (!s || !out)
        return -1;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
    {
        base = 16;
        s += 2;
    }
    for (; *s; s++)
    {
        uint32_t d;
        if (*s >= '0' && *s <= '9')
            d = (uint32_t)(*s - '0');
        else if (base == 16 && *s >= 'a' && *s <= 'f')
            d = (uint32_t)(*s - 'a' + 10);
        else if (base == 16 && *s >= 'A' && *s <= 'F')
            d = (uint32_t)(*s - 'A' + 10);
        else
            return -1;
        v = v * (uint32_t)base + d;
        any = 1;
    }
    if (!any)
        return -1;
    *out = v;
    return 0;
}

static int print_page(const log_query_resp_t *resp, uint32_t limit,
                      uint32_t *shown)
{
    size_t off = 0;

    while (off + sizeof(log_hdr_t) <= resp->used_bytes && *shown < limit)
    {
        const log_hdr_t *hdr =
            (const log_hdr_t *)(const void *)(g_page + off);

        if (!log_record_valid(hdr, resp->used_bytes - off))
            break;
        log_record_format(hdr, log_record_msg(hdr), g_text, sizeof(g_text));
        printf("%s", g_text);
        off += log_record_size(hdr->msg_len);
        (*shown)++;
    }
    return 0;
}

int main(int argc, char **argv)
{
    log_filter_t filter;
    uint32_t limit = 0xFFFFFFFFu;
    log_client_t client;
    uint32_t index = 0;
    uint32_t shown = 0;

    log_filter_init(&filter);
    for (int i = 1; i < argc; i++)
    {
        const char *arg = argv[i];
        const char *val = (i + 1 < argc) ? argv[i + 1] : 0;

        if ((strcmp(arg, "-s") == 0) && val)
        {
            const int sev = log_severity_parse(val);
            if (sev < 0)
            {
                printf("logread: bad severity '%s'\n", val);
                return 1;
            }
            filter.min_severity = (uint8_t)sev;
            i++;
        }
        else if ((strcmp(arg, "-c") == 0) && val)
        {
            filter.component_len =
                log_component_copy(filter.component, val);
            i++;
        }
        else if ((strcmp(arg, "-p") == 0) && val)
        {
            if (parse_u32(val, &filter.pid) < 0)
            {
                printf("logread: bad pid '%s'\n", val);
                return 1;
            }
            i++;
        }
        else if ((strcmp(arg, "-e") == 0) && val)
        {
            uint32_t ev;
            if (parse_u32(val, &ev) < 0 || ev > 0xFFFFu)
            {
                printf("logread: bad event '%s'\n", val);
                return 1;
            }
            filter.event_id = (uint16_t)ev;
            i++;
        }
        else if ((strcmp(arg, "-n") == 0) && val)
        {
            if (parse_u32(val, &limit) < 0)
            {
                printf("logread: bad count '%s'\n", val);
                return 1;
            }
            i++;
        }
        else
        {
            usage();
            return 1;
        }
    }

    if (log_client_init(&client) < 0)
    {
        printf("logread: log service unavailable (%d)\n", errno);
        return 1;
    }

    for (int round = 0; round < 100000 && shown < limit; round++)
    {
        log_query_resp_t resp;

        if (log_query(&client, &filter, index, 512, g_page, sizeof(g_page),
                      &resp) < 0)
        {
            printf("logread: query failed (%d)\n", errno);
            log_client_destroy(&client);
            return 1;
        }
        (void)print_page(&resp, limit, &shown);
        if (resp.count == 0 || index + resp.count >= resp.total)
            break;
        index = resp.next_index;
    }

    log_client_destroy(&client);
    return 0;
}
