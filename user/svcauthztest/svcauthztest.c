// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/svcauthztest/svcauthztest.c - service control authorization
 * separation (plan 0.10-03 §3.9 / B6e).
 *
 * Each case runs in a forked child with an exact capability set (and
 * optionally uid 0) and sends one request with harmless invalid arguments,
 * so the reply distinguishes authorization from work:
 *
 *   - authorized: the op runs and reports its own argument error
 *     (-ENOENT for an unknown service, -EINVAL for a bad power mode or
 *     device id, 0 for a status query),
 *   - unauthorized: -EPERM before anything is touched.
 *
 * Matrix:
 *   svc START/STOP/RESTART      CAP_SERVICE_CONTROL only
 *   svc POWER                  CAP_SYSTEM_SHUTDOWN (or the interim policy)
 *   drvmgr UNBIND              CAP_DRIVER_CONTROL only
 *
 * For each op the test proves that the three capabilities alone, no
 * capability, and uid 0 without capabilities (which is not a privilege)
 * produce exactly the expected accept/deny.
 *
 * Prints "svcauthztest: PASS" or "svcauthztest: FAIL (n)".
 */
#include <errno.h>
#include <ipc.h>
#include <stdio.h>
#include <svc_ipc.h>
#include <stdlib.h>
#include <unistd.h>

#include <drv_ipc.h>

static int g_svc_ep = -1;
static int g_drv_ep = -1;
static int g_failures;

typedef struct authz_case
{
    const char *name;
    int        endpoint;   /* 0 = svc, 1 = drvmgr */
    cap_t      caps;       /* capability set the child keeps */
    int        uid0;       /* child becomes uid 0 before dropping caps */
    uint32_t   proto;
    uint64_t   w0;
    uint64_t   w1;
    int32_t    expect;     /* expected words[0] */
} authz_case_t;

static const authz_case_t g_cases[] = {
    /* START on a missing service: accepted command, unknown name. */
    { "start/service-control", 0, CAP_SERVICE_CONTROL, 0, SVC_IPC_PROTO,
      SVC_OP_START, 0, -ENOENT },
    { "start/driver-control",  0, CAP_DRIVER_CONTROL, 0, SVC_IPC_PROTO,
      SVC_OP_START, 0, -EPERM },
    { "start/system-shutdown", 0, CAP_SYSTEM_SHUTDOWN, 0, SVC_IPC_PROTO,
      SVC_OP_START, 0, -EPERM },
    { "start/no-cap",          0, 0, 0, SVC_IPC_PROTO, SVC_OP_START, 0, -EPERM },
    { "start/uid0-no-cap",     0, 0, 1, SVC_IPC_PROTO, SVC_OP_START, 0, -EPERM },

    /* STOP and RESTART use the same gate as START. */
    { "stop/service-control",  0, CAP_SERVICE_CONTROL, 0, SVC_IPC_PROTO,
      SVC_OP_STOP, 0, -ENOENT },
    { "restart/service-control", 0, CAP_SERVICE_CONTROL, 0, SVC_IPC_PROTO,
      SVC_OP_RESTART, 0, -ENOENT },
    { "restart/uid0-no-cap",    0, 0, 1, SVC_IPC_PROTO, SVC_OP_RESTART, 0,
      -EPERM },

    /*
     * POWER with an invalid mode: an authorized caller reaches mode
     * validation (-EINVAL) without the coordinator ever starting.
     */
    { "power/system-shutdown", 0, CAP_SYSTEM_SHUTDOWN, 0, SVC_IPC_PROTO,
      SVC_POWER_W0(7), 0, -EINVAL },
    { "power/service-control", 0, CAP_SERVICE_CONTROL, 0, SVC_IPC_PROTO,
      SVC_POWER_W0(7), 0, -EPERM },
    { "power/driver-control",  0, CAP_DRIVER_CONTROL, 0, SVC_IPC_PROTO,
      SVC_POWER_W0(7), 0, -EPERM },
    { "power/no-cap",          0, 0, 0, SVC_IPC_PROTO, SVC_POWER_W0(7), 0,
      -EPERM },
    /* Interim pre-Auth-B policy: the boot identity may request power. */
    { "power/uid0-no-cap",     0, 0, 1, SVC_IPC_PROTO, SVC_POWER_W0(7), 0,
      -EINVAL },

    /* DRV_OP_UNBIND with dev_id 0: authorized reaches argument validation. */
    { "unbind/driver-control", 1, CAP_DRIVER_CONTROL, 0, DRV_IPC_PROTO,
      DRV_OP_UNBIND, 0, -EINVAL },
    { "unbind/service-control", 1, CAP_SERVICE_CONTROL, 0, DRV_IPC_PROTO,
      DRV_OP_UNBIND, 0, -EPERM },
    { "unbind/system-shutdown", 1, CAP_SYSTEM_SHUTDOWN, 0, DRV_IPC_PROTO,
      DRV_OP_UNBIND, 0, -EPERM },
    { "unbind/no-cap",         1, 0, 0, DRV_IPC_PROTO, DRV_OP_UNBIND, 0,
      -EPERM },
    { "unbind/uid0-no-cap",    1, 0, 1, DRV_IPC_PROTO, DRV_OP_UNBIND, 0,
      -EPERM },
};

static void run_case(const authz_case_t *tc)
{
    const int pid = fork();

    if (pid == 0)
    {
        if (tc->uid0 && setuid(0) < 0)
            exit(90);

        const cap_t drop = CAP_ALL_AUTH_A & ~tc->caps;
        if (cap_drop(drop, drop, CAP_ALL_AUTH_A) < 0)
            exit(91);

        mupix_ipc_msg_t m;
        ipc_msg_init(&m, tc->proto);
        m.words[0] = tc->w0;
        m.words[1] = tc->w1;
        m.deadline_ns = 3000ULL * 1000000ULL;

        const int ep = tc->endpoint ? g_drv_ep : g_svc_ep;
        if (ipc_call_v2(ep, &m) < 0)
        {
            printf("svcauthztest: %s: call failed (errno %d)\n", tc->name,
                   errno);
            exit(92);
        }
        const int32_t got = (int32_t)(int64_t)m.words[0];
        if (got != tc->expect)
        {
            printf("svcauthztest: %s: got %d, expected %d\n", tc->name,
                   (int)got, (int)tc->expect);
            exit(1);
        }
        exit(0);
    }

    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) != pid)
    {
        printf("svcauthztest: FAIL: %s: cannot run child\n", tc->name);
        g_failures++;
        return;
    }
    if (!(WIFEXITED(status) && WEXITSTATUS(status) == 0))
    {
        printf("svcauthztest: FAIL: %s\n", tc->name);
        g_failures++;
    }
    else
    {
        printf("svcauthztest: PASS: %s\n", tc->name);
    }
}

int main(void)
{
    printf("svcauthztest: service control authorization\n");

    g_svc_ep = service_open(SVC_SERVICE_NAME, ACCESS_IPC_CALL);
    g_drv_ep = service_open(DRV_SERVICE_NAME, ACCESS_IPC_CALL);
    if (g_svc_ep < 0 || g_drv_ep < 0)
    {
        printf("svcauthztest: FAIL: cannot open the control endpoints\n");
        return 1;
    }

    for (size_t i = 0; i < sizeof(g_cases) / sizeof(g_cases[0]); i++)
        run_case(&g_cases[i]);

    close(g_svc_ep);
    close(g_drv_ep);

    if (g_failures)
    {
        printf("svcauthztest: FAIL (%d)\n", g_failures);
        return 1;
    }
    printf("svcauthztest: PASS\n");
    return 0;
}
