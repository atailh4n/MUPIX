// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/id/id.c - report the process credentials.
 *
 * Prints the real/effective/saved user and group ids, the supplementary
 * groups and the effective capability mask from the PROC_CRED information
 * class (libc/include/query.h, task 02 V6).  The first two fields keep the
 * historical "uid=N gid=N" prefix that boot scripts match.
 *
 * Output goes to fd 1, so redirection and pipelines work like any other
 * program.
 */
#include <query.h>
#include <stdio.h>

int main(int argc, char *argv[])
{
    query_proc_cred_t info;

    (void)argc;
    (void)argv;

    if (sys_query(SYS_QUERY_SELF, QUERY_PROC_CRED, &info, sizeof(info)) < 0)
    {
        printf("id: PROC_CRED query failed\n");
        return 1;
    }

    printf("uid=%u gid=%u euid=%u egid=%u suid=%u sgid=%u groups=",
           (unsigned)info.uid, (unsigned)info.gid, (unsigned)info.euid,
           (unsigned)info.egid, (unsigned)info.suid, (unsigned)info.sgid);
    for (uint32_t i = 0; i < info.ngroups; i++)
        printf(i ? ",%u" : "%u", (unsigned)info.groups[i]);
    printf(" caps=0x%08llx\n",
           (unsigned long long)info.cap_effective);
    return 0;
}
