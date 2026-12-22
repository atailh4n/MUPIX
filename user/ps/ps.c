// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/ps/ps.c - list processes and threads.
 *
 * The table comes from the kernel information classes (libc/include/
 * query.h): PROC_BASIC gives one row per process (used for the leader's
 * process-level state), THREAD_BASIC one row per thread.  No process
 * server is involved: the kernel checks this process's own credential and
 * SYS_QUERY_ALL only returns what it may see.
 *
 *   PID      TID      COMM             STATE   CPU
 */
#include <query.h>
#include <stdio.h>

#define PS_BUF_SIZE 4096u
#define PS_MAP_MAX  128

static uint64_t g_buf[PS_BUF_SIZE / sizeof(uint64_t)];

static int32_t g_pid_map[PS_MAP_MAX];
static uint32_t g_state_map[PS_MAP_MAX];
static int g_map_count;

typedef void (*ps_row_fn)(const void *rec);

/* Walk one list class to the end, calling @fn for every record. */
static int query_walk(unsigned int cls, size_t rec_size, ps_row_fn fn)
{
    uint32_t index = 0;

    for (;;)
    {
        query_list_hdr_t *hdr = (query_list_hdr_t *)g_buf;
        const uint8_t *recs = (const uint8_t *)g_buf + sizeof(*hdr);
        int n;

        hdr->index = index;
        n = sys_query(SYS_QUERY_ALL, cls, g_buf, PS_BUF_SIZE);
        if (n < 0)
            return n;

        for (uint32_t i = 0; i < hdr->count; i++)
            fn(recs + (size_t)i * rec_size);

        index += hdr->count;
        if (hdr->count == 0 || index >= hdr->total)
            break;
    }
    return 0;
}

static void map_proc(const void *recp)
{
    const query_proc_basic_t *rec = (const query_proc_basic_t *)recp;

    if (g_map_count >= PS_MAP_MAX)
        return;
    g_pid_map[g_map_count] = rec->pid;
    g_state_map[g_map_count] = rec->state;
    g_map_count++;
}

static uint32_t proc_state(int32_t pid, uint32_t thread_state)
{
    for (int i = 0; i < g_map_count; i++)
        if (g_pid_map[i] == pid)
            return g_state_map[i];
    return thread_state;
}

static const char *state_name(uint32_t state)
{
    switch (state) {
    case QUERY_STATE_RUNNING: return "RUNNING";
    case QUERY_STATE_READY:   return "READY";
    case QUERY_STATE_BLOCKED: return "SLEEP";
    case QUERY_STATE_ZOMBIE:  return "ZOMBIE";
    case QUERY_STATE_STOPPED: return "STOPPED";
    default:                 return "?";
    }
}

static void pad_str(const char *s, int width)
{
    int n = 0;

    while (s && s[n]) {
        putchar(s[n]);
        n++;
    }
    while (n++ < width)
        putchar(' ');
}

static void pad_dec(int v, int width)
{
    char buf[12];
    int n = 0;
    int i = 0;

    if (v < 0) {
        putchar('-');
        v = -v;
    }
    do {
        buf[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v > 0);
    for (i = n - 1; i >= 0; i--)
        putchar(buf[i]);
    while (n++ < width)
        putchar(' ');
}

static void print_thread(const void *recp)
{
    const query_thread_basic_t *rec = (const query_thread_basic_t *)recp;
    const uint32_t state = (rec->tid == rec->pid)
                               ? proc_state(rec->pid, rec->state)
                               : rec->state;

    pad_dec(rec->pid, 9);
    pad_dec(rec->tid, 9);
    pad_str(rec->comm, 17);
    pad_str(state_name(state), 8);
    if (rec->cpu < 0)
        putchar('-');
    else
        pad_dec(rec->cpu, 1);
    putchar('\n');
}

int main(void)
{
    g_map_count = 0;
    if (query_walk(QUERY_PROC_BASIC, sizeof(query_proc_basic_t),
                   map_proc) < 0)
    {
        printf("ps: PROC_BASIC query failed\n");
        return 1;
    }

    printf("PID      TID      COMM             STATE   CPU\n");
    if (query_walk(QUERY_THREAD_BASIC, sizeof(query_thread_basic_t),
                   print_thread) < 0)
    {
        printf("ps: THREAD_BASIC query failed\n");
        return 1;
    }
    return 0;
}
