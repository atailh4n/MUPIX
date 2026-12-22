// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/dmesg/dmesg.c - print the kernel log (plan 00 L9).
 *
 * Two read paths, as the plan requires:
 *   default  LOG_QUERY through logd with the kernel-source filter, so the
 *            kernel records are merged with everything else logd holds;
 *   -k       SYS_DMESG directly on the kernel ring, with a cursor so a
 *            small buffer still walks the whole ring exactly once.
 */
#include <errno.h>
#include <log.h>
#include <log_client.h>
#include <log_proto.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static char g_page[64 * 1024];
static char g_text[LOG_MSG_MAX + 160];

static void usage(void)
{
    printf("usage: dmesg [-k]\n");
}

/* Print one LOG_QUERY page; returns the number of records printed. */
static int print_page(const log_query_resp_t *resp)
{
    size_t off = 0;
    int printed = 0;

    while (off + sizeof(log_hdr_t) <= resp->used_bytes)
    {
        const log_hdr_t *hdr =
            (const log_hdr_t *)(const void *)(g_page + off);

        if (!log_record_valid(hdr, resp->used_bytes - off))
            break;
        log_record_format(hdr, log_record_msg(hdr), g_text, sizeof(g_text));
        printf("%s", g_text);
        off += log_record_size(hdr->msg_len);
        printed++;
    }
    return printed;
}

static int dmesg_query(void)
{
    log_client_t client;
    log_filter_t filter;
    uint32_t index = 0;

    if (log_client_init(&client) < 0)
    {
        printf("dmesg: log service unavailable (%d)\n", errno);
        return 1;
    }

    log_filter_init(&filter);
    filter.source = LOG_SRC_KERNEL;

    for (int round = 0; round < 100000; round++)
    {
        log_query_resp_t resp;

        if (log_query(&client, &filter, index, 512, g_page, sizeof(g_page),
                      &resp) < 0)
        {
            printf("dmesg: query failed (%d)\n", errno);
            log_client_destroy(&client);
            return 1;
        }
        (void)print_page(&resp);
        if (resp.count == 0 || index + resp.count >= resp.total)
            break;
        index = resp.next_index;
    }

    log_client_destroy(&client);
    return 0;
}

static int dmesg_direct(void)
{
    char buf[4096];
    uint64_t cursor = 0;

    /* The cursor always advances, so this terminates; the bound is only
     * a guard against a broken kernel. */
    for (unsigned round = 0; round < 4096; round++)
    {
        const int n = dmesg(buf, sizeof(buf), &cursor);
        if (n < 0)
        {
            printf("dmesg: failed (%d)\n", n);
            return 1;
        }
        if (n == 0)
            break;
        printf("%s", buf);
    }
    return 0;
}

int main(int argc, char **argv)
{
    int direct = 0;

    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "-k") == 0)
            direct = 1;
        else
        {
            usage();
            return 1;
        }
    }

    return direct ? dmesg_direct() : dmesg_query();
}
