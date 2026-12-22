// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/logctl/logctl.c - read the logd counters (plan 00 L4).
 *
 * The plan gives this tool exactly one job: LOG_STATS.  The output is
 * key=value lines so scripts can grep a single counter.
 */
#include <errno.h>
#include <log.h>
#include <log_client.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* One LOG_STATS round trip, printed as key=value lines. */

int main(int argc, char **argv)
{
    log_client_t client;
    log_stats_t st;

    if (argc > 1 && strcmp(argv[1], "stats") != 0)
    {
        printf("usage: logctl [stats]\n");
        return 1;
    }
    if (log_client_init(&client) < 0)
    {
        printf("logctl: log service unavailable (%d)\n", errno);
        return 1;
    }
    if (log_stats(&client, &st) < 0)
    {
        printf("logctl: stats failed (%d)\n", errno);
        log_client_destroy(&client);
        return 1;
    }
    log_client_destroy(&client);

    printf("seq_last=%llu\n", (unsigned long long)st.seq_last);
    printf("records=%llu\n", (unsigned long long)st.records);
    printf("bytes=%llu\n", (unsigned long long)st.bytes);
    printf("dropped=%llu\n", (unsigned long long)st.dropped);
    printf("writes=%llu\n", (unsigned long long)st.writes);
    printf("queries=%llu\n", (unsigned long long)st.queries);
    printf("storage_bytes=%llu\n", (unsigned long long)st.storage_bytes);
    printf("storage_dropped=%llu\n",
           (unsigned long long)st.storage_dropped);
    printf("capacity_records=%u\n", st.capacity_records);
    printf("capacity_bytes=%u\n", st.capacity_bytes);
    printf("degraded=%u\n", st.degraded);
    return 0;
}
