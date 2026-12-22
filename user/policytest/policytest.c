// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <device.h>
#include <errno.h>
#include <ipc.h>
#include <mupix_ids.h>
#include <svc_ipc.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/*
 * user/policytest/policytest.c - init service policy applied to a real
 * service (Auth-A A10).
 *
 * Started by init as an IPC v2 service with the policytest policy line
 * (exactly CAP_SYSLOG).  It proves the token really replaced init's whole
 * capability set:
 *
 *   - the three capability sets are exactly {CAP_SYSLOG},
 *   - a CAP_SYSLOG operation (dmesg) succeeds,
 *   - a CAP_DEVICE_CLAIM operation (dma_create) fails with EPERM.
 *
 * The boot test looks for "policytest: PASS" in the boot log.
 */

static int parse_u32(const char *s, uint32_t *out)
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

static int notify_ready(int ctl_ep, uint32_t id, uint32_t gen)
{
    mupix_ipc_msg_t m;

    if (ctl_ep < 0)
        return -1;
    ipc_msg_init(&m, SVC_IPC_PROTO);
    m.words[0] = (uint64_t)SVC_OP_READY | ((uint64_t)id << 32);
    m.words[1] = (uint64_t)gen;
    m.words[2] = 1u; /* proto_version */
    m.deadline_ns = 3000ull * 1000000ull;
    if (ipc_call_v2(ctl_ep, &m) < 0)
        return -1;
    return (int)(int64_t)m.words[0];
}

int main(int argc, char **argv)
{
    cred_info_t info;
    int failures = 0;
    int ctl_ep = -1;
    uint32_t id = 0, gen = 0;

    if (argc >= 5)
    {
        (void)parse_u32(argv[3], &id);
        (void)parse_u32(argv[4], &gen);
        {
            uint32_t v = 0;
            if (parse_u32(argv[2], &v) == 0)
                ctl_ep = (int)v;
        }
    }

    if (getcred(&info) < 0)
        return 1;

    printf("policytest: identity uid=%u gid=%u ngroups=%u caps=0x%x\n",
           (unsigned)info.uid, (unsigned)info.gid, (unsigned)info.ngroups,
           (unsigned)(uint32_t)info.cap_effective);

    if (info.uid == MUPIX_UID_POLICYTEST &&
        info.euid == MUPIX_UID_POLICYTEST &&
        info.gid == MUPIX_GID_SVC_POLICYTEST &&
        info.egid == MUPIX_GID_SVC_POLICYTEST && info.ngroups == 0)
        printf("policytest: identity matches the policy\n");
    else
        failures++;

    if (info.cap_permitted == CAP_SYSLOG &&
        info.cap_effective == CAP_SYSLOG &&
        info.cap_inheritable == CAP_SYSLOG)
        printf("policytest: capability sets match the policy\n");
    else
        failures++;

    {
        char buf[128];

        if (dmesg(buf, sizeof(buf), NULL) >= 0)
            printf("policytest: CAP_SYSLOG is enforced\n");
        else
            failures++;
    }
    if (dma_create(4096) >= 0)
        failures++; /* CAP_DEVICE_CLAIM must be absent */
    else if (errno == EPERM)
        printf("policytest: CAP_DEVICE_CLAIM is absent\n");
    else
        failures++;

    if (notify_ready(ctl_ep, id, gen) < 0)
    {
        printf("policytest: ready failed (ctl=%d id=%u gen=%u)\n", ctl_ep,
               (unsigned)id, (unsigned)gen);
        failures++;
    }

    printf("policytest: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
