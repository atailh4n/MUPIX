// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/ps/ps.c - list processes and threads.
 *
 * With a process server reachable by name (/services/proc) the table comes
 * from the ring-3 server (proc_list through IPC); otherwise it falls back
 * to the kernel's own ps syscall.  The format is the kernel dump's:
 *
 *   PID      TID      COMM             STATE   CPU
 *
 * The server snapshot has no CPU field (mupix_proc_info is the fixed ABI
 * layout), so the CPU column shows '-' when the list came from the server;
 * the kernel fallback prints the real CPU.
 */
#include <proc_ipc.h>
#include <stdio.h>
#include <unistd.h>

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

static const char *state_name(uint32_t state)
{
    switch (state) {
    case PROC_STATE_RUNNING: return "RUNNING";
    case PROC_STATE_READY:   return "READY";
    case PROC_STATE_BLOCKED: return "SLEEP";
    case PROC_STATE_ZOMBIE:  return "ZOMBIE";
    default:                return "?";
    }
}

int main(void)
{
    mupix_proc_info_t rows[PROC_IPC_MAX_ENTRIES];
    int n;

    if (!proc_ipc_available()) {
        ps();
        return 0;
    }

    n = proc_list_client(rows, PROC_IPC_MAX_ENTRIES);
    if (n < 0) {
        /* The descriptor was open but the server did not answer: the
         * kernel's own ps is always there. */
        ps();
        return 0;
    }

    printf("PID      TID      COMM             STATE   CPU\n");
    for (int i = 0; i < n; i++) {
        pad_dec(rows[i].pid, 9);
        pad_dec(rows[i].tid, 9);
        pad_str(rows[i].comm, 17);
        pad_str(state_name(rows[i].state), 8);
        putchar('-');
        putchar('\n');
    }
    return 0;
}
