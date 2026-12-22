// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * tests/test_shutdown.c - PID 1 shutdown coordinator core (plan 0.10-03
 * B6d).  Compiles the real user/init/shutdown.c (SHUTDOWN_HOST_TEST) with a
 * fake ops vtable and checks the phase order and the error policy:
 *
 *   - SYNC always precedes STOP_FS/STOP_BLOCK/UNBIND,
 *   - sync -EIO aborts unless --force,
 *   - unmount -EBUSY continues, -EIO aborts,
 *   - stop timeout is recorded and continues,
 *   - quarantine is recorded and continues,
 *   - block flush -EIO aborts unless --force,
 *   - arch_power failure returns to the caller with the system up,
 *   - quiesce stops after DMA verification,
 *   - invalid mode/flags never call an op.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "shutdown.h"

/* Recorded call codes. */
enum
{
    C_FREEZE = 1,
    C_UNFREEZE,
    C_SESSIONS,
    C_DETACH,
    C_LIST,
    C_SYNC,
    C_UNMOUNT,
    C_STOP,
    C_FLUSH,
    C_UNBIND,
    C_DMA,
    C_FINAL,
    C_POWER,
};

static int g_calls[128];
static int g_ncalls;
static uint64_t g_now = 1000;

/* Fault knobs. */
static int g_sync_rc;
static int g_unmount_rc;
static int g_flush_rc;
static int g_dma_rc;
static int g_power_rc;
static int g_stop_rc;
static int g_jump_after_sync;
static uint32_t g_dma_quarantine;
static uint32_t g_sessions_pid;

static int g_failures;

#define CHECK(cond, msg)                                                      \
    do                                                                        \
    {                                                                         \
        if (cond)                                                             \
            printf("  PASS: %s\n", msg);                                       \
        else                                                                  \
        {                                                                     \
            printf("  FAIL: %s\n", msg);                                       \
            g_failures++;                                                     \
        }                                                                     \
    } while (0)

static void record(int code, int value)
{
    if (g_ncalls + 2 > (int)(sizeof(g_calls) / sizeof(g_calls[0])))
        return;
    g_calls[g_ncalls++] = code;
    g_calls[g_ncalls++] = value;
}

static int calls_are(const int *expected, int count)
{
    if (g_ncalls != count * 2)
        return 0;
    for (int i = 0; i < count * 2; i++)
        if (g_calls[i] != expected[i])
            return 0;
    return 1;
}

static void reset(void)
{
    g_ncalls = 0;
    g_now = 1000;
    g_sync_rc = 0;
    g_unmount_rc = 0;
    g_flush_rc = 0;
    g_dma_rc = 0;
    g_power_rc = 0;
    g_stop_rc = 0;
    g_jump_after_sync = 0;
    g_dma_quarantine = 0;
    g_sessions_pid = 0;
}

/* ---- fake ops ---- */

static void f_log(void *ctx, uint32_t phase, uint16_t event, int32_t status,
                  const char *detail)
{
    (void)ctx; (void)phase; (void)event; (void)status; (void)detail;
}

static uint64_t f_now(void *ctx)
{
    (void)ctx;
    return g_now;
}

static int f_freeze(void *ctx) { (void)ctx; record(C_FREEZE, 0); return 0; }
static int f_unfreeze(void *ctx) { (void)ctx; record(C_UNFREEZE, 0); return 0; }

static int f_sessions(void *ctx, uint32_t requester, uint32_t *stopped)
{
    (void)ctx;
    g_sessions_pid = requester;
    record(C_SESSIONS, (int)requester);
    *stopped = 3;
    return 0;
}

static int f_detach(void *ctx) { (void)ctx; record(C_DETACH, 0); return 0; }

static int f_list(void *ctx, uint32_t *ids, uint32_t max, uint32_t *count)
{
    (void)ctx; (void)max;
    record(C_LIST, 0);
    ids[0] = 1;
    ids[1] = 2;
    *count = 2;
    return 0;
}

static int f_sync(void *ctx, uint32_t id)
{
    (void)ctx;
    record(C_SYNC, (int)id);
    if (g_jump_after_sync)
        g_now += SHUTDOWN_BUDGET_MS + 1;
    return g_sync_rc;
}

static int f_unmount(void *ctx, uint32_t id, uint32_t *handles)
{
    (void)ctx;
    record(C_UNMOUNT, (int)id);
    *handles = g_unmount_rc == -EBUSY ? 2 : 0;
    return g_unmount_rc;
}

static int f_stop(void *ctx, const char *name, uint32_t timeout)
{
    (void)ctx; (void)timeout;
    record(C_STOP, strcmp(name, "fs") == 0 ? 1 : 2);
    g_now += 50;
    return g_stop_rc;
}

static int f_flush(void *ctx) { (void)ctx; record(C_FLUSH, 0); return g_flush_rc; }

static int f_unbind(void *ctx, uint32_t *count)
{
    (void)ctx;
    record(C_UNBIND, 0);
    *count = 4;
    return 0;
}

static int f_dma(void *ctx, uint32_t *active, uint32_t *quarantine)
{
    (void)ctx;
    record(C_DMA, 0);
    *active = g_dma_rc == -EBUSY ? 1 : 0;
    *quarantine = g_dma_quarantine;
    return g_dma_rc;
}

static int f_final(void *ctx) { (void)ctx; record(C_FINAL, 0); return 0; }

static int f_power(void *ctx, uint32_t mode)
{
    (void)ctx;
    record(C_POWER, (int)mode);
    return g_power_rc;
}

static const shutdown_ops_t g_ops = {
    .log = f_log,
    .now_ms = f_now,
    .freeze = f_freeze,
    .unfreeze = f_unfreeze,
    .sessions_down = f_sessions,
    .log_detach = f_detach,
    .fs_list = f_list,
    .fs_sync = f_sync,
    .fs_unmount = f_unmount,
    .svc_stop_wait = f_stop,
    .block_flush = f_flush,
    .unbind = f_unbind,
    .dma_verify = f_dma,
    .final_log = f_final,
    .arch_power = f_power,
};

static int run(uint32_t mode, uint32_t flags, shutdown_result_t *result)
{
    shutdown_t sd;

    return shutdown_run(&sd, &g_ops, 0, mode, flags, 4242, result);
}

/* ---- cases ---- */

static void test_happy_poweroff(void)
{
    static const int expected[] = {
        C_FREEZE, 0, C_SESSIONS, 4242, C_DETACH, 0, C_LIST, 0,
        C_SYNC, 1, C_SYNC, 2, C_UNMOUNT, 1, C_UNMOUNT, 2,
        C_STOP, 1, C_FLUSH, 0, C_STOP, 2, C_UNBIND, 0, C_DMA, 0,
        C_FINAL, 0, C_POWER, SVC_POWER_OFF,
    };
    shutdown_result_t r;

    reset();
    CHECK(run(SVC_POWER_OFF, 0, &r) == 1, "poweroff reaches the power hook");
    CHECK(calls_are(expected, (int)(sizeof(expected) / sizeof(expected[0]) / 2)),
          "poweroff phase order: sync before every stop");
    CHECK(r.status == 0 && r.synced_volumes == 2 && r.unbound_drivers == 4,
          "poweroff summary counts");
    CHECK(g_sessions_pid == 4242, "the requester pid reaches the stop policy");
}

static void test_quiesce(void)
{
    static const int expected[] = {
        C_FREEZE, 0, C_SESSIONS, 4242, C_DETACH, 0, C_LIST, 0,
        C_SYNC, 1, C_SYNC, 2, C_UNMOUNT, 1, C_UNMOUNT, 2,
        C_STOP, 1, C_FLUSH, 0, C_STOP, 2, C_UNBIND, 0, C_DMA, 0,
    };
    shutdown_result_t r;

    reset();
    CHECK(run(SVC_POWER_QUIESCE, 0, &r) == 0, "quiesce completes");
    CHECK(calls_are(expected, (int)(sizeof(expected) / sizeof(expected[0]) / 2)),
          "quiesce stops after DMA verify (no final log, no power)");
    CHECK(r.last_phase == SVC_POWER_PHASE_DMA_VERIFY, "quiesce last phase");
}

static void test_sync_failure(void)
{
    shutdown_result_t r;

    reset();
    g_sync_rc = -EIO;
    CHECK(run(SVC_POWER_OFF, 0, &r) == -EIO, "sync -EIO aborts");
    CHECK(r.last_phase == SVC_POWER_PHASE_SYNC, "abort reports SYNC");
    CHECK(g_calls[g_ncalls - 2] == C_UNFREEZE, "abort returns to running policy");
    for (int i = 0; i < g_ncalls; i += 2)
        CHECK(g_calls[i] != C_STOP, "no service was stopped after a failed sync");
}

static void test_sync_failure_forced(void)
{
    shutdown_result_t r;

    reset();
    g_sync_rc = -EIO;
    CHECK(run(SVC_POWER_OFF, SVC_POWER_F_FORCE, &r) == 1,
          "sync -EIO with --force still powers off");
    CHECK(r.status == 0, "forced poweroff reports success");
}

static void test_unmount_busy(void)
{
    shutdown_result_t r;

    reset();
    g_unmount_rc = -EBUSY;
    CHECK(run(SVC_POWER_OFF, 0, &r) == 1, "unmount -EBUSY continues");
}

static void test_unmount_eio(void)
{
    shutdown_result_t r;

    reset();
    g_unmount_rc = -EIO;
    CHECK(run(SVC_POWER_OFF, 0, &r) == -EIO, "unmount -EIO aborts");
    CHECK(run(SVC_POWER_OFF, SVC_POWER_F_FORCE, &r) == 1,
          "unmount -EIO with --force powers off");
}

static void test_stop_timeout(void)
{
    shutdown_result_t r;

    reset();
    g_stop_rc = -ETIMEDOUT;
    CHECK(run(SVC_POWER_OFF, 0, &r) == 1,
          "stop timeout is recorded and the chain continues");
}

static void test_quarantine(void)
{
    shutdown_result_t r;

    reset();
    g_dma_rc = -EBUSY;
    g_dma_quarantine = 2;
    CHECK(run(SVC_POWER_OFF, 0, &r) == 1, "DMA quarantine does not block S5");
    CHECK(r.quarantine_devices == 2, "quarantine count is reported");
}

static void test_flush_failure(void)
{
    shutdown_result_t r;

    reset();
    g_flush_rc = -EIO;
    CHECK(run(SVC_POWER_OFF, 0, &r) == -EIO, "block flush -EIO aborts");
    CHECK(r.last_phase == SVC_POWER_PHASE_FLUSH_BLOCK, "flush abort phase");
    CHECK(run(SVC_POWER_OFF, SVC_POWER_F_FORCE, &r) == 1,
          "block flush -EIO with --force powers off");
}

static void test_power_hook_failure(void)
{
    shutdown_result_t r;

    reset();
    g_power_rc = -ENODEV;
    CHECK(run(SVC_POWER_OFF, 0, &r) == -ENODEV, "arch_power failure aborts");
    CHECK(r.last_phase == SVC_POWER_PHASE_POWER_OFF, "power failure phase");
    CHECK(g_calls[g_ncalls - 2] == C_UNFREEZE, "system stays up after power failure");
}

static void test_budget(void)
{
    shutdown_result_t r;

    reset();
    g_jump_after_sync = 1;
    CHECK(run(SVC_POWER_OFF, 0, &r) == 1,
          "budget overrun after a completed sync forces S5");

    reset();
    g_jump_after_sync = 1;
    CHECK(run(SVC_POWER_QUIESCE, 0, &r) == -ETIMEDOUT,
          "quiesce aborts when the budget is exceeded");
}

static void test_invalid(void)
{
    shutdown_result_t r;

    reset();
    CHECK(run(7, 0, &r) == -EINVAL, "invalid mode is rejected");
    CHECK(g_ncalls == 0, "no op runs for an invalid mode");
    CHECK(run(SVC_POWER_OFF, 2, &r) == -EINVAL, "invalid flag is rejected");
    CHECK(g_ncalls == 0, "no op runs for an invalid flag");
}

int main(void)
{
    printf("test_shutdown: PID 1 shutdown coordinator core\n");

    test_happy_poweroff();
    test_quiesce();
    test_sync_failure();
    test_sync_failure_forced();
    test_unmount_busy();
    test_unmount_eio();
    test_stop_timeout();
    test_quarantine();
    test_flush_failure();
    test_power_hook_failure();
    test_budget();
    test_invalid();

    if (g_failures)
    {
        printf("test_shutdown: FAILED (%d)\n", g_failures);
        return 1;
    }
    printf("test_shutdown: PASSED\n");
    return 0;
}
