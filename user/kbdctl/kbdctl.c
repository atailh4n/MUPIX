// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/kbdctl/kbdctl.c - Userspace keyboard layout control CLI (MUPIX 0.7-G).
 *
 * Talks to /services/input (hosted by consrv) over IPC v2:
 *   kbdctl get              print active userspace keyboard layout
 *   kbdctl list             print available layouts (us, trq, de)
 *   kbdctl set <layout>     switch active keyboard layout live in userspace
 */
#include <errno.h>
#include <input.h>
#include <ipc.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void usage(void)
{
    printf("usage: kbdctl <get|list|set <us|trq|de>>\n");
}

int main(int argc, char **argv)
{
    const char *cmd = argc >= 2 ? argv[1] : "get";

    int ep = service_open(INPUT_SERVICE_NAME, ACCESS_IPC_CALL);
    if (ep < 0)
    {
        printf("kbdctl: cannot open /services/%s (errno %d)\n",
               INPUT_SERVICE_NAME, errno);
        return 1;
    }

    mupix_ipc_msg_t m;
    ipc_msg_init(&m, INPUT_IPC_PROTO);
    m.deadline_ns = 3000ULL * 1000000ULL;

    if (strcmp(cmd, "get") == 0)
    {
        m.words[0] = INPUT_OP_GET_LAYOUT;
        if (ipc_call_v2(ep, &m) < 0 || (int64_t)m.words[0] < 0)
        {
            printf("kbdctl: get failed (errno %d)\n", errno);
            close(ep);
            return 1;
        }
        char name[8];
        input_unpack_short(m.words[1], name);
        printf("%s\n", name);
    }
    else if (strcmp(cmd, "list") == 0)
    {
        m.words[0] = INPUT_OP_LIST_LAYOUTS;
        if (ipc_call_v2(ep, &m) < 0 || (int64_t)m.words[0] < 0)
        {
            printf("kbdctl: list failed (errno %d)\n", errno);
            close(ep);
            return 1;
        }
        char buf[24];
        for (int w = 0; w < 3; w++)
        {
            for (int b = 0; b < 8; b++)
                buf[w * 8 + b] = (char)((m.words[1 + w] >> (b * 8)) & 0xFFu);
        }
        buf[23] = '\0';
        printf("%s\n", buf);
    }
    else if (strcmp(cmd, "set") == 0 && argc >= 3)
    {
        m.words[0] = INPUT_OP_SET_LAYOUT;
        m.words[1] = input_pack_short(argv[2]);
        if (ipc_call_v2(ep, &m) < 0)
        {
            printf("kbdctl: IPC failed (errno %d)\n", errno);
            close(ep);
            return 1;
        }
        const int st = (int)(int64_t)m.words[0];
        if (st < 0)
        {
            printf("kbdctl: unknown layout '%s' (available: us trq de)\n",
                   argv[2]);
            close(ep);
            return 1;
        }
        char name[8];
        input_unpack_short(m.words[1], name);
        printf("kbdctl: layout set to %s\n", name);
    }
    else
    {
        usage();
        close(ep);
        return 1;
    }

    close(ep);
    return 0;
}
