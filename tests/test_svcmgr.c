// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stddef.h>
#include <stdint.h>
#include <log.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "user/init/svcmgr.h"

/*
 * Real-code host test suite for MUPIX 0.7-B Service Manager (user/init/svcmgr.c).
 *
 * Drives the exact service manager core with a deterministic mock OS vtable
 * that tracks spawned PIDs, open supervisor FDs, published service names,
 * delivered signals (SIGTERM/SIGKILL), and diagnostic log lines.
 */

static int tests_passed = 0;
static int tests_failed = 0;

#define TEST_BEGIN(name) \
    printf("Testing: %s...\n", name)

#define TEST_ASSERT(cond, msg) \
    do { \
        if (cond) { \
            tests_passed++; \
        } else { \
            printf("  FAIL: %s (line %d)\n", msg, __LINE__); \
            tests_failed++; \
        } \
    } while (0)

#define TEST_ASSERT_EQ(a, b, msg) \
    do { \
        long long _va = (long long)(a); \
        long long _vb = (long long)(b); \
        if (_va == _vb) { \
            tests_passed++; \
        } else { \
            printf("  FAIL: %s (got %lld, expected %lld, line %d)\n", \
                   msg, _va, _vb, __LINE__); \
            tests_failed++; \
        } \
    } while (0)

/* ------------------------------------------------------------------ */
/* Deterministic mock OS environment                                   */
/* ------------------------------------------------------------------ */

typedef struct mock_os
{
    int next_pid;
    int open_fds;
    int published_count;
    int fail_publish;
    int fail_exec_id;        /* service id forced to fail exec, or -1 */
    int pipe_ready_flag[SVC_MAX_SERVICES]; /* 0=pending, 1=ready, -1=eof */
    int last_sig_pid[32];
    int last_sig_num[32];
    int sig_count;
    int audit_crash;
    int audit_restart;
    char logs[4096];
} mock_os_t;

static void mock_init(mock_os_t *os)
{
    memset(os, 0, sizeof(*os));
    os->next_pid = 100;
    os->fail_exec_id = -1;
}

static int mock_spawn(void *ctx, svc_entry_t *svc, uint64_t now_ms)
{
    mock_os_t *os = (mock_os_t *)ctx;
    (void)now_ms;

    if ((int)svc->id == os->fail_exec_id)
        return -SVC_ERR_EXEC;

    svc->pid = os->next_pid++;
    if (svc->spec.proto == SVC_PROTO_CONSOLE)
    {
        svc->client_ep_fd = 10 + (int)svc->id;
        svc->aux_ep_fd = 30 + (int)svc->id;
        os->open_fds += 2;
    }
    else if (svc->spec.proto == SVC_PROTO_PIPE_READY)
    {
        svc->client_ep_fd = 10 + (int)svc->id;
        svc->ready_pipe_fd = 40 + (int)svc->id;
        os->open_fds += 2;
    }
    else if (svc->spec.proto == SVC_PROTO_IPC_V2)
    {
        svc->client_ep_fd = 10 + (int)svc->id;
        os->open_fds += 1;
    }
    return 0;
}

static int mock_poll_ready(void *ctx, svc_entry_t *svc)
{
    mock_os_t *os = (mock_os_t *)ctx;
    const int r = os->pipe_ready_flag[svc->id];
    if (r != 0 && svc->ready_pipe_fd >= 0)
    {
        svc->ready_pipe_fd = -1;
        os->open_fds--;
    }
    return r;
}

static int mock_publish(void *ctx, svc_entry_t *svc)
{
    mock_os_t *os = (mock_os_t *)ctx;
    (void)svc;
    if (os->fail_publish)
        return -1;
    os->published_count++;
    return 0;
}

static void mock_unpublish(void *ctx, svc_entry_t *svc)
{
    mock_os_t *os = (mock_os_t *)ctx;
    (void)svc;
    if (os->published_count > 0)
        os->published_count--;
}

static int mock_signal(void *ctx, int pid, int sig)
{
    mock_os_t *os = (mock_os_t *)ctx;
    if (os->sig_count < 32)
    {
        os->last_sig_pid[os->sig_count] = pid;
        os->last_sig_num[os->sig_count] = sig;
        os->sig_count++;
    }
    return 0;
}

static void mock_cleanup_fds(void *ctx, svc_entry_t *svc)
{
    mock_os_t *os = (mock_os_t *)ctx;
    if (svc->client_ep_fd >= 0) { os->open_fds--; svc->client_ep_fd = -1; }
    if (svc->aux_ep_fd >= 0) { os->open_fds--; svc->aux_ep_fd = -1; }
    if (svc->ready_pipe_fd >= 0) { os->open_fds--; svc->ready_pipe_fd = -1; }
}

static void mock_log(void *ctx, const char *msg)
{
    mock_os_t *os = (mock_os_t *)ctx;
    size_t cur = strlen(os->logs);
    size_t add = strlen(msg);
    if (cur + add + 2 < sizeof(os->logs))
    {
        memcpy(os->logs + cur, msg, add);
        os->logs[cur + add] = '\n';
        os->logs[cur + add + 1] = '\0';
    }
}

static void mock_audit(void *ctx, const char *name, uint32_t generation,
                       uint16_t event_id, int32_t error, const char *detail)
{
    mock_os_t *os = (mock_os_t *)ctx;
    (void)name;
    (void)generation;
    (void)error;
    (void)detail;
    if (event_id == LOG_EVENT_SERVICE_CRASH)
        os->audit_crash++;
    else if (event_id == LOG_EVENT_SERVICE_RESTART)
        os->audit_restart++;
}

static const svcmgr_ops_t mock_ops = {
    .spawn       = mock_spawn,
    .poll_ready  = mock_poll_ready,
    .publish     = mock_publish,
    .unpublish   = mock_unpublish,
    .signal      = mock_signal,
    .cleanup_fds = mock_cleanup_fds,
    .log         = mock_log,
    .audit       = mock_audit,
};

static char *read_file_text(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = calloc(1, (size_t)sz + 1);
    if (!buf)
    {
        fclose(f);
        return NULL;
    }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[n] = '\0';
    *out_len = n;
    return buf;
}

/* ------------------------------------------------------------------ */
/* Test 1: IPC v2 svc_ipc ABI & name packing                           */
/* ------------------------------------------------------------------ */

static void test_svc_ipc_abi(void)
{
    TEST_BEGIN("svc_ipc 64-byte ABI and name packing");

    TEST_ASSERT_EQ(sizeof(mupix_svc_info_t), 64u, "mupix_svc_info_t is 64 bytes");
    TEST_ASSERT_EQ(offsetof(mupix_svc_info_t, name), 0u, "offset name == 0");
    TEST_ASSERT_EQ(offsetof(mupix_svc_info_t, publish), 24u, "offset publish == 24");
    TEST_ASSERT_EQ(offsetof(mupix_svc_info_t, state), 40u, "offset state == 40");
    TEST_ASSERT_EQ(offsetof(mupix_svc_info_t, pid), 44u, "offset pid == 44");
    TEST_ASSERT_EQ(offsetof(mupix_svc_info_t, generation), 48u, "offset generation == 48");
    TEST_ASSERT_EQ(offsetof(mupix_svc_info_t, restarts), 52u, "offset restarts == 52");
    TEST_ASSERT_EQ(offsetof(mupix_svc_info_t, last_error), 56u, "offset last_error == 56");
    TEST_ASSERT_EQ(offsetof(mupix_svc_info_t, flags), 60u, "offset flags == 60");

    uint64_t words[4] = { 0, 0, 0, 0 };
    char out[SVC_NAME_MAX];

    svc_ipc_pack_name(words, "filesystem");
    svc_ipc_unpack_name(words, out);
    TEST_ASSERT(strcmp(out, "filesystem") == 0, "short name round-trips");

    svc_ipc_pack_name(words, "123456789012345678901234567890");
    svc_ipc_unpack_name(words, out);
    TEST_ASSERT_EQ(strlen(out), SVC_NAME_MAX - 1, "long name cleanly truncated + NUL");
}

/* ------------------------------------------------------------------ */
/* Test 2: Real profile files (default.conf & headless.conf)           */
/* ------------------------------------------------------------------ */

static void test_parse_real_profiles(void)
{
    TEST_BEGIN("Real profiles/default.conf and profiles/headless.conf");

    mock_os_t os;
    svcmgr_t mgr;
    size_t len = 0;

    char *def = read_file_text("profiles/default.conf", &len);
    TEST_ASSERT(def != NULL, "read profiles/default.conf");
    mock_init(&os);
    svcmgr_init(&mgr, &mock_ops, &os);
    TEST_ASSERT_EQ(svcmgr_parse_profile(&mgr, def, len), 9, "default profile has 9 entries");
    TEST_ASSERT_EQ(svcmgr_validate(&mgr), 0, "default profile validates cleanly");
    TEST_ASSERT(svcmgr_find(&mgr, "shell") >= 0, "default profile contains shell session");
    const int disp_idx = svcmgr_find(&mgr, "display");
    TEST_ASSERT(disp_idx >= 0, "default profile contains the display terminal");
    TEST_ASSERT_EQ(disp_idx >= 0 ? mgr.services[disp_idx].spec.proto
                                : SVC_PROTO_SESSION,
                   SVC_PROTO_CONSOLE,
                   "display terminal uses the console endpoint pair");
    const int dm_idx = svcmgr_find(&mgr, "drvmgr");
    TEST_ASSERT(dm_idx >= 0, "default profile contains drvmgr");
    TEST_ASSERT_EQ(mgr.services[dm_idx].spec.proto, SVC_PROTO_IPC_V2,
                   "drvmgr uses native IPC v2 readiness");
    const int fs_idx = svcmgr_find(&mgr, "fs");
    const int blk_idx = svcmgr_find(&mgr, "block");
    TEST_ASSERT(fs_idx >= 0 && strcmp(mgr.services[fs_idx].spec.args,
                                      "--mount /disk --device auto --uid logd") == 0,
                "default profile fs service parses args=");
    TEST_ASSERT(fs_idx >= 0 && blk_idx >= 0, "default has block and fs");
    TEST_ASSERT_EQ(mgr.services[fs_idx].dep_idx[0], blk_idx, "fs requires block");
    free(def);

    char *hdl = read_file_text("profiles/headless.conf", &len);
    TEST_ASSERT(hdl != NULL, "read profiles/headless.conf");
    mock_init(&os);
    svcmgr_init(&mgr, &mock_ops, &os);
    TEST_ASSERT_EQ(svcmgr_parse_profile(&mgr, hdl, len), 7, "headless profile has 7 entries");
    TEST_ASSERT_EQ(svcmgr_validate(&mgr), 0, "headless profile validates cleanly");
    TEST_ASSERT_EQ(svcmgr_find(&mgr, "shell"), -1, "headless profile has no shell");
    TEST_ASSERT(svcmgr_find(&mgr, "drvmgr") >= 0, "headless profile contains drvmgr");
    free(hdl);

    char *min = read_file_text("profiles/minimal.conf", &len);
    TEST_ASSERT(min != NULL, "read profiles/minimal.conf");
    mock_init(&os);
    svcmgr_init(&mgr, &mock_ops, &os);
    TEST_ASSERT_EQ(svcmgr_parse_profile(&mgr, min, len), 4, "minimal profile has 4 entries");
    TEST_ASSERT_EQ(svcmgr_validate(&mgr), 0, "minimal profile validates cleanly");
    TEST_ASSERT(svcmgr_find(&mgr, "console") >= 0, "minimal has console");
    TEST_ASSERT(svcmgr_find(&mgr, "drvmgr") >= 0, "minimal has drvmgr");
    TEST_ASSERT(svcmgr_find(&mgr, "shell") >= 0, "minimal has shell");
    TEST_ASSERT_EQ(svcmgr_find(&mgr, "block"), -1, "minimal omits block");
    free(min);

    /* Reject malformed profile syntax & unknown key. */
    const char *bad = "[service]\nname=x\nexec=/x\nbogus_key=1\n";
    svcmgr_init(&mgr, &mock_ops, &os);
    TEST_ASSERT_EQ(svcmgr_parse_profile(&mgr, bad, strlen(bad)), -1,
                   "unknown profile key rejected");
}

/* ------------------------------------------------------------------ */
/* Test 3: Cycle & missing mandatory dep isolation                     */
/* ------------------------------------------------------------------ */

static void test_invalid_chains_isolated(void)
{
    TEST_BEGIN("Dependency cycles and missing mandatory deps isolated from healthy services");

    const char *prof =
        "[service]\nname=console\nexec=/consrv\npublish=console\nproto=console\n"
        "[service]\nname=a\nexec=/a\nrequires=b\n"
        "[service]\nname=b\nexec=/b\nrequires=c\n"
        "[service]\nname=c\nexec=/c\nrequires=a\n"
        "[service]\nname=d\nexec=/d\nrequires=a\n"
        "[service]\nname=e\nexec=/e\nrequires=ghost\n"
        "[service]\nname=f\nexec=/f\nrequires=e\n"
        "[service]\nname=selfloop\nexec=/s\nrequires=selfloop\n"
        "[service]\nname=proc\nexec=/procsrv\npublish=proc\nproto=pipe\n";

    mock_os_t os;
    svcmgr_t mgr;
    mock_init(&os);
    svcmgr_init(&mgr, &mock_ops, &os);

    TEST_ASSERT_EQ(svcmgr_parse_profile(&mgr, prof, strlen(prof)), 9, "parsed 9 entries");
    TEST_ASSERT_EQ(svcmgr_validate(&mgr), 7, "7 invalid services detected");

    TEST_ASSERT_EQ(mgr.services[svcmgr_find(&mgr, "a")].state, SVC_STATE_INVALID, "cycle node a invalid");
    TEST_ASSERT_EQ(mgr.services[svcmgr_find(&mgr, "b")].state, SVC_STATE_INVALID, "cycle node b invalid");
    TEST_ASSERT_EQ(mgr.services[svcmgr_find(&mgr, "c")].state, SVC_STATE_INVALID, "cycle node c invalid");
    TEST_ASSERT_EQ(mgr.services[svcmgr_find(&mgr, "d")].state, SVC_STATE_INVALID, "dependent d of cycle invalid");
    TEST_ASSERT_EQ(mgr.services[svcmgr_find(&mgr, "e")].state, SVC_STATE_INVALID, "missing dep e invalid");
    TEST_ASSERT_EQ(mgr.services[svcmgr_find(&mgr, "f")].state, SVC_STATE_INVALID, "transitive f invalid");
    TEST_ASSERT_EQ(mgr.services[svcmgr_find(&mgr, "selfloop")].state, SVC_STATE_INVALID, "self-loop invalid");
    TEST_ASSERT(strstr(os.logs, "dependency cycle:") != NULL, "cycle diagnostic logged");
    TEST_ASSERT(strstr(os.logs, "missing mandatory dependency") != NULL, "missing dep diagnostic logged");

    /* Unaffected services (console, proc) still boot cleanly! */
    const int proc_id = svcmgr_find(&mgr, "proc");
    svcmgr_step(&mgr, 100);
    TEST_ASSERT_EQ(mgr.services[svcmgr_find(&mgr, "console")].state, SVC_STATE_READY, "console boots READY");
    TEST_ASSERT_EQ(mgr.services[proc_id].state, SVC_STATE_STARTING, "proc starts normally");
    os.pipe_ready_flag[proc_id] = 1;
    svcmgr_step(&mgr, 110);
    TEST_ASSERT_EQ(mgr.services[proc_id].state, SVC_STATE_READY, "proc reaches READY");
}

/* ------------------------------------------------------------------ */
/* Test 4: Boot ordering & session isolation (shell kill != service)   */
/* ------------------------------------------------------------------ */

static void test_boot_order_and_session_isolation(void)
{
    TEST_BEGIN("Dependency boot order and session isolation (killing shell keeps service PIDs)");

    size_t len = 0;
    char *def = read_file_text("profiles/default.conf", &len);
    TEST_ASSERT(def != NULL, "read default.conf");

    mock_os_t os;
    svcmgr_t mgr;
    mock_init(&os);
    svcmgr_init(&mgr, &mock_ops, &os);
    svcmgr_parse_profile(&mgr, def, len);
    free(def);
    svcmgr_validate(&mgr);

    const int i_con   = svcmgr_find(&mgr, "console");
    const int i_blk   = svcmgr_find(&mgr, "block");
    const int i_fs    = svcmgr_find(&mgr, "fs");
    const int i_net   = svcmgr_find(&mgr, "net");
    const int i_proc  = svcmgr_find(&mgr, "proc");
    const int i_drv   = svcmgr_find(&mgr, "drvmgr");
    const int i_log   = svcmgr_find(&mgr, "logd");
    const int i_shell = svcmgr_find(&mgr, "shell");

    svcmgr_step(&mgr, 0);
    /*
     * The head of the profile starts alone (plan 0.10-03 B10): logd must be
     * READY before the other boot services start, so its ring captures
     * their records.  The gate is one-shot and never blocks a later boot.
     */
    TEST_ASSERT_EQ(mgr.services[i_log].state, SVC_STATE_STARTING, "logd STARTING first");
    TEST_ASSERT_EQ(mgr.services[i_con].state, SVC_STATE_WAITING, "console waits for logd");
    TEST_ASSERT_EQ(mgr.services[i_blk].state, SVC_STATE_WAITING, "block waits for logd");
    TEST_ASSERT_EQ(mgr.services[i_drv].state, SVC_STATE_WAITING, "drvmgr waits for logd");
    TEST_ASSERT_EQ(mgr.services[i_fs].state, SVC_STATE_WAITING, "fs WAITING on block");
    TEST_ASSERT_EQ(mgr.services[i_net].state, SVC_STATE_WAITING, "net WAITING on drvmgr");
    TEST_ASSERT_EQ(mgr.services[i_shell].state, SVC_STATE_WAITING, "shell waits until boot settles");

    /* logd is the first service and signals readiness natively too. */
    TEST_ASSERT_EQ(svcmgr_handle_ready(&mgr, mgr.services[i_log].id,
                                       mgr.services[i_log].generation, 1u, 10),
                   0, "logd IPC v2 READY accepted");
    TEST_ASSERT_EQ(mgr.services[i_log].state, SVC_STATE_READY, "logd READY");

    svcmgr_step(&mgr, 5);
    TEST_ASSERT_EQ(mgr.services[i_con].state, SVC_STATE_READY, "console READY after logd");
    TEST_ASSERT_EQ(mgr.services[i_blk].state, SVC_STATE_STARTING, "block STARTING");
    TEST_ASSERT_EQ(mgr.services[i_drv].state, SVC_STATE_STARTING, "drvmgr STARTING");

    /* drvmgr sends native IPC v2 SVC_OP_READY handshake */
    TEST_ASSERT_EQ(svcmgr_handle_ready(&mgr, mgr.services[i_drv].id,
                                       mgr.services[i_drv].generation, 1u, 15),
                   0, "drvmgr IPC v2 READY accepted");
    TEST_ASSERT_EQ(mgr.services[i_drv].state, SVC_STATE_READY, "drvmgr READY");

    /* proc, block, and drvmgr READY -> fs spawns on block, net spawns on drvmgr */
    os.pipe_ready_flag[i_proc] = 1;
    os.pipe_ready_flag[i_blk] = 1;
    svcmgr_step(&mgr, 20);
    TEST_ASSERT_EQ(mgr.services[i_blk].state, SVC_STATE_READY, "block READY");
    TEST_ASSERT_EQ(mgr.services[i_proc].state, SVC_STATE_READY, "proc READY");
    TEST_ASSERT_EQ(mgr.services[i_fs].state, SVC_STATE_STARTING, "fs spawned after block READY");
    TEST_ASSERT_EQ(mgr.services[i_fs].dep_gen[0], 1u, "fs recorded block generation 1");
    TEST_ASSERT_EQ(mgr.services[i_net].state, SVC_STATE_STARTING, "net spawned after drvmgr READY");
    TEST_ASSERT_EQ(mgr.services[i_net].dep_gen[0], 1u, "net recorded drvmgr generation 1");
    TEST_ASSERT_EQ(mgr.services[i_shell].state, SVC_STATE_WAITING, "shell waits for fs/net to finish starting");

    /* fs and net become READY -> boot settles -> shell launches! */
    os.pipe_ready_flag[i_fs] = 1;
    os.pipe_ready_flag[i_net] = 1;
    svcmgr_step(&mgr, 30);
    TEST_ASSERT_EQ(mgr.services[i_fs].state, SVC_STATE_READY, "fs READY");
    TEST_ASSERT_EQ(mgr.services[i_net].state, SVC_STATE_READY, "net READY");
    TEST_ASSERT_EQ(mgr.services[i_shell].state, SVC_STATE_READY, "shell session launched");

    const int con_pid   = mgr.services[i_con].pid;
    const int blk_pid   = mgr.services[i_blk].pid;
    const int fs_pid    = mgr.services[i_fs].pid;
    const int net_pid   = mgr.services[i_net].pid;
    const int proc_pid  = mgr.services[i_proc].pid;
    const int drv_pid   = mgr.services[i_drv].pid;
    const int sh_pid_1  = mgr.services[i_shell].pid;

    /* Kill shell (SIGKILL = 137): shell respawns, ALL services keep exact PIDs! */
    svcmgr_on_child_exit(&mgr, sh_pid_1, 137, 100);
    svcmgr_step(&mgr, 100);
    TEST_ASSERT_EQ(mgr.services[i_shell].state, SVC_STATE_READY, "shell respawned immediately");
    TEST_ASSERT(mgr.services[i_shell].pid != sh_pid_1, "shell has new PID");
    TEST_ASSERT_EQ(mgr.services[i_shell].generation, 2u, "shell generation bumped to 2");
    TEST_ASSERT_EQ(mgr.services[i_con].pid, con_pid, "console PID unchanged");
    TEST_ASSERT_EQ(mgr.services[i_blk].pid, blk_pid, "block PID unchanged");
    TEST_ASSERT_EQ(mgr.services[i_fs].pid, fs_pid, "fs PID unchanged");
    TEST_ASSERT_EQ(mgr.services[i_net].pid, net_pid, "net PID unchanged");
    TEST_ASSERT_EQ(mgr.services[i_proc].pid, proc_pid, "proc PID unchanged");
    TEST_ASSERT_EQ(mgr.services[i_drv].pid, drv_pid, "drvmgr PID unchanged");

    /* Reparented orphan exit is ignored cleanly. */
    svcmgr_on_child_exit(&mgr, 99999, 0, 110);
    TEST_ASSERT_EQ(mgr.services[i_blk].pid, blk_pid, "orphan reap did not disturb services");

    svc_entry_t *session = &mgr.services[i_shell];
    for (unsigned n = 0; n < 12; n++) {
        uint64_t now = 120 + 250 * n;
        int before = session->pid;
        svcmgr_on_child_exit(&mgr, before, 0, now);
        svcmgr_step(&mgr, now);
        TEST_ASSERT_EQ(session->state, SVC_STATE_BACKOFF, "logout cannot spin on EOF");
        svcmgr_step(&mgr, now + 200);
        TEST_ASSERT_EQ(session->state, SVC_STATE_READY, "logout keeps the session available");
        TEST_ASSERT(session->pid != before, "fresh session PID");
    }
    TEST_ASSERT_EQ(session->restart_hist_count, 1u, "only the original crash counts");
    TEST_ASSERT_EQ(mgr.services[i_drv].pid, drv_pid, "driver manager survives repeated logout");
}

/* ------------------------------------------------------------------ */
/* Test 5: Exec failure vs ready timeout & stale generation rejection  */
/* ------------------------------------------------------------------ */

static void test_exec_error_timeout_and_stale_ready(void)
{
    TEST_BEGIN("Distinct exec vs ready-timeout errors and stale generation READY rejection");

    const char *prof =
        "[service]\nname=badbin\nexec=/missing\nproto=ipc2\nversion=2\n"
        "restart=never\n"
        "[service]\nname=slowsvc\nexec=/slow\npublish=slow\nproto=ipc2\nversion=2\n"
        "restart=on-failure\nmax_restarts=3\nwindow_ms=10000\nbackoff_ms=100\nready_timeout_ms=500\n";

    mock_os_t os;
    svcmgr_t mgr;
    mock_init(&os);
    svcmgr_init(&mgr, &mock_ops, &os);
    svcmgr_parse_profile(&mgr, prof, strlen(prof));
    svcmgr_validate(&mgr);

    const int i_bad  = svcmgr_find(&mgr, "badbin");
    const int i_slow = svcmgr_find(&mgr, "slowsvc");
    os.fail_exec_id = i_bad;

    svcmgr_step(&mgr, 0);
    TEST_ASSERT_EQ(mgr.services[i_bad].state, SVC_STATE_FAILED, "badbin failed");
    TEST_ASSERT_EQ(mgr.services[i_bad].last_error, SVC_ERR_EXEC, "exec failure reported as SVC_ERR_EXEC");

    TEST_ASSERT_EQ(mgr.services[i_slow].state, SVC_STATE_STARTING, "slowsvc gen 1 starting");
    TEST_ASSERT_EQ(mgr.services[i_slow].generation, 1u, "slowsvc at gen 1");
    const int pid_gen1 = mgr.services[i_slow].pid;

    /* Advance past ready_timeout_ms (500 ms) without READY signal */
    svcmgr_step(&mgr, 500);
    TEST_ASSERT_EQ(mgr.services[i_slow].last_error, SVC_ERR_READY_TIMEOUT,
                   "timeout reported distinctly as SVC_ERR_READY_TIMEOUT");
    TEST_ASSERT_EQ(mgr.services[i_slow].state, SVC_STATE_STOPPING, "timed-out svc stopping");
    TEST_ASSERT_EQ(os.sig_count, 1, "SIGKILL sent on ready timeout");
    TEST_ASSERT_EQ(os.last_sig_num[0], 9, "signal was SIGKILL (9)");

    /* Reap gen 1 -> enters BACKOFF, open FDs drop to 0 */
    svcmgr_on_child_exit(&mgr, pid_gen1, 137, 510);
    TEST_ASSERT_EQ(os.open_fds, 0, "zero leaked supervisor FDs after timeout reap");
    TEST_ASSERT_EQ(mgr.services[i_slow].state, SVC_STATE_BACKOFF, "entered backoff");

    /* Backoff expires (510 + 100 = 610) -> gen 2 starts */
    svcmgr_step(&mgr, 620);
    TEST_ASSERT_EQ(mgr.services[i_slow].state, SVC_STATE_STARTING, "slowsvc gen 2 starting");
    TEST_ASSERT_EQ(mgr.services[i_slow].generation, 2u, "slowsvc at gen 2");

    /* Late READY from old gen 1 MUST be rejected! */
    TEST_ASSERT_EQ(svcmgr_handle_ready(&mgr, (uint32_t)i_slow, 1u, 2u, 625), -1,
                   "stale generation 1 READY rejected");
    TEST_ASSERT_EQ(mgr.services[i_slow].state, SVC_STATE_STARTING, "still starting after stale READY");

    /* Wrong protocol version MUST be rejected! */
    TEST_ASSERT_EQ(svcmgr_handle_ready(&mgr, (uint32_t)i_slow, 2u, 99u, 626), -1,
                   "mismatched protocol version READY rejected");

    /* Valid gen 2 READY accepted and published! */
    TEST_ASSERT_EQ(svcmgr_handle_ready(&mgr, (uint32_t)i_slow, 2u, 2u, 630), 0,
                   "valid gen 2 READY accepted");
    TEST_ASSERT_EQ(mgr.services[i_slow].state, SVC_STATE_READY, "slowsvc now READY");
    TEST_ASSERT_EQ(os.published_count, 1, "slowsvc published under /services");
}

/* ------------------------------------------------------------------ */
/* Test 6: Reverse-order stop, grace SIGKILL, crash propagation        */
/* ------------------------------------------------------------------ */

static void test_reverse_stop_and_crash_cascade(void)
{
    TEST_BEGIN("Reverse-order stop, SIGTERM->SIGKILL grace, and dependency crash recovery");

    const char *prof =
        "[service]\nname=blk\nexec=/blk\npublish=block\nproto=ipc2\nversion=2\n"
        "restart=on-failure\nmax_restarts=3\nwindow_ms=10000\nbackoff_ms=100\nstop_timeout_ms=300\n"
        "[service]\nname=fs\nexec=/fs\npublish=fs\nproto=ipc2\nversion=2\nrequires=blk\n"
        "restart=on-failure\nmax_restarts=3\nwindow_ms=10000\nbackoff_ms=100\nstop_timeout_ms=300\n"
        "[service]\nname=app\nexec=/app\npublish=app\nproto=ipc2\nversion=2\nrequires=fs\n"
        "restart=on-failure\nmax_restarts=3\nwindow_ms=10000\nbackoff_ms=100\nstop_timeout_ms=300\n";

    mock_os_t os;
    svcmgr_t mgr;
    mock_init(&os);
    svcmgr_init(&mgr, &mock_ops, &os);
    svcmgr_parse_profile(&mgr, prof, strlen(prof));
    svcmgr_validate(&mgr);

    const int i_blk = svcmgr_find(&mgr, "blk");
    const int i_fs  = svcmgr_find(&mgr, "fs");
    const int i_app = svcmgr_find(&mgr, "app");

    /* Bring chain blk -> fs -> app to READY */
    svcmgr_step(&mgr, 0);
    svcmgr_handle_ready(&mgr, (uint32_t)i_blk, 1, 2, 10);
    svcmgr_step(&mgr, 10);
    svcmgr_handle_ready(&mgr, (uint32_t)i_fs, 1, 2, 20);
    svcmgr_step(&mgr, 20);
    svcmgr_handle_ready(&mgr, (uint32_t)i_app, 1, 2, 30);
    TEST_ASSERT_EQ(os.published_count, 3, "all 3 services published");

    const int blk_p = mgr.services[i_blk].pid;
    const int fs_p  = mgr.services[i_fs].pid;
    const int app_p = mgr.services[i_app].pid;

    /* Stop blk -> reverse order: ONLY app gets SIGTERM first! */
    TEST_ASSERT_EQ(svcmgr_cmd_stop(&mgr, "blk", 100), 0, "stop blk requested");
    TEST_ASSERT_EQ(os.published_count, 0, "all 3 unpublished immediately");
    TEST_ASSERT_EQ(os.sig_count, 1, "only top dependent (app) signaled first");
    TEST_ASSERT_EQ(os.last_sig_pid[0], app_p, "first SIGTERM went to app");
    TEST_ASSERT_EQ(os.last_sig_num[0], 15, "first signal was SIGTERM");

    /* app ignores SIGTERM -> after 300ms grace, escalates to SIGKILL */
    svcmgr_step(&mgr, 400);
    TEST_ASSERT_EQ(os.sig_count, 2, "SIGKILL escalated to app");
    TEST_ASSERT_EQ(os.last_sig_pid[1], app_p, "SIGKILL went to app");
    TEST_ASSERT_EQ(os.last_sig_num[1], 9, "signal was SIGKILL");

    /* app exits -> now fs gets SIGTERM (blk still waits) */
    svcmgr_on_child_exit(&mgr, app_p, 137, 410);
    svcmgr_step(&mgr, 410);
    TEST_ASSERT_EQ(os.sig_count, 3, "fs signaled next");
    TEST_ASSERT_EQ(os.last_sig_pid[2], fs_p, "SIGTERM went to fs");

    /* fs exits -> now blk gets SIGTERM */
    svcmgr_on_child_exit(&mgr, fs_p, 0, 420);
    svcmgr_step(&mgr, 420);
    TEST_ASSERT_EQ(os.sig_count, 4, "blk signaled last");
    TEST_ASSERT_EQ(os.last_sig_pid[3], blk_p, "SIGTERM went to blk");

    /* blk exits -> all STOPPED and ZERO open FDs! */
    svcmgr_on_child_exit(&mgr, blk_p, 0, 430);
    TEST_ASSERT_EQ(mgr.services[i_blk].state, SVC_STATE_STOPPED, "blk STOPPED");
    TEST_ASSERT_EQ(mgr.services[i_fs].state, SVC_STATE_STOPPED, "fs STOPPED");
    TEST_ASSERT_EQ(mgr.services[i_app].state, SVC_STATE_STOPPED, "app STOPPED");
    TEST_ASSERT_EQ(os.open_fds, 0, "zero leaked supervisor FDs after full stop");

    /* Start app -> automatically wakes stopped dependencies blk & fs! */
    TEST_ASSERT_EQ(svcmgr_cmd_start(&mgr, "app", 500), 0, "start app cascades to deps");
    svcmgr_handle_ready(&mgr, (uint32_t)i_blk, 2, 2, 510);
    svcmgr_step(&mgr, 510);
    svcmgr_handle_ready(&mgr, (uint32_t)i_fs, 2, 2, 520);
    svcmgr_step(&mgr, 520);
    svcmgr_handle_ready(&mgr, (uint32_t)i_app, 2, 2, 530);
    TEST_ASSERT_EQ(mgr.services[i_app].state, SVC_STATE_READY, "chain recovered to READY");

    /* Crash blk -> fs & app cascade-stop, then recover once blk gen 3 is READY! */
    svcmgr_on_child_exit(&mgr, mgr.services[i_blk].pid, 139, 600);
    svcmgr_step(&mgr, 600);
    TEST_ASSERT_EQ(mgr.services[i_blk].state, SVC_STATE_BACKOFF, "crashed blk in backoff");
    TEST_ASSERT_EQ(mgr.services[i_fs].state, SVC_STATE_STOPPING, "fs stopping on blk crash");
    TEST_ASSERT_EQ(mgr.services[i_app].state, SVC_STATE_STOPPING, "app stopping on blk crash");

    svcmgr_on_child_exit(&mgr, mgr.services[i_app].pid, 0, 610);
    svcmgr_step(&mgr, 610);
    svcmgr_on_child_exit(&mgr, mgr.services[i_fs].pid, 0, 620);
    TEST_ASSERT_EQ(mgr.services[i_fs].state, SVC_STATE_WAITING, "fs waits for new blk gen");
    TEST_ASSERT_EQ(mgr.services[i_app].state, SVC_STATE_WAITING, "app waits for new fs gen");

    /* Backoff finishes -> blk spawns gen 3 -> ready -> fs gen 3 -> app gen 3 */
    svcmgr_step(&mgr, 800);
    TEST_ASSERT_EQ(mgr.services[i_blk].generation, 3u, "blk spawned gen 3");
    svcmgr_handle_ready(&mgr, (uint32_t)i_blk, 3, 2, 810);
    svcmgr_step(&mgr, 810);
    TEST_ASSERT_EQ(mgr.services[i_fs].dep_gen[0], 3u, "fs bound to blk gen 3");
    svcmgr_handle_ready(&mgr, (uint32_t)i_fs, 3, 2, 820);
    svcmgr_step(&mgr, 820);
    svcmgr_handle_ready(&mgr, (uint32_t)i_app, 3, 2, 830);
    TEST_ASSERT_EQ(mgr.services[i_app].state, SVC_STATE_READY, "full chain recovered at gen 3");
}

/* ------------------------------------------------------------------ */
/* Test 7: Restart budget exhaustion and sliding window reset          */
/* ------------------------------------------------------------------ */

static void test_restart_budget_and_window(void)
{
    TEST_BEGIN("Bounded restart budget, exponential backoff, and window reset");

    const char *prof =
        "[service]\nname=flaky\nexec=/flaky\npublish=flaky\nproto=ipc2\nversion=1\n"
        "restart=on-failure\nmax_restarts=3\nwindow_ms=5000\nbackoff_ms=100\n";

    mock_os_t os;
    svcmgr_t mgr;
    mock_init(&os);
    svcmgr_init(&mgr, &mock_ops, &os);
    svcmgr_parse_profile(&mgr, prof, strlen(prof));
    svcmgr_validate(&mgr);

    const int id = 0;
    uint64_t t = 0;

    /* Start gen 1, then crash 3 times within window -> restarts 1, 2, 3 */
    svcmgr_step(&mgr, t);
    for (int k = 1; k <= 3; k++)
    {
        svcmgr_handle_ready(&mgr, 0, (uint32_t)k, 1, t + 5);
        t += 10;
        svcmgr_on_child_exit(&mgr, mgr.services[id].pid, 1, t);
        TEST_ASSERT_EQ(mgr.services[id].state, SVC_STATE_BACKOFF, "entered backoff");
        TEST_ASSERT_EQ(os.open_fds, 0, "FDs cleaned on crash");
        t = mgr.services[id].backoff_until_ms;
        svcmgr_step(&mgr, t);
        TEST_ASSERT_EQ(mgr.services[id].state, SVC_STATE_STARTING, "restarted after backoff");
    }
    TEST_ASSERT_EQ(os.audit_crash, 3, "each crash is audited");
    TEST_ASSERT_EQ(os.audit_restart, 3, "each scheduled restart is audited");

    /* 4th crash inside 5000ms window exhausts budget -> FAILED, stops retrying! */
    svcmgr_handle_ready(&mgr, 0, 4, 1, t + 5);
    t += 10;
    svcmgr_on_child_exit(&mgr, mgr.services[id].pid, 1, t);
    TEST_ASSERT_EQ(mgr.services[id].state, SVC_STATE_FAILED, "budget exhausted -> FAILED");
    TEST_ASSERT_EQ(mgr.services[id].last_error, SVC_ERR_BUDGET_EXHAUSTED,
                   "last_error == SVC_ERR_BUDGET_EXHAUSTED");
    TEST_ASSERT_EQ(os.open_fds, 0, "zero leaked FDs after budget exhaustion");
    TEST_ASSERT_EQ(os.audit_crash, 4, "budget exhaustion is audited as a crash");
    TEST_ASSERT_EQ(os.audit_restart, 3, "no restart audit after exhaustion");

    /* Advancing time does NOT auto-restart a FAILED service */
    svcmgr_step(&mgr, t + 20000);
    TEST_ASSERT_EQ(mgr.services[id].state, SVC_STATE_FAILED, "stays FAILED until admin start");

    /* Snapshot reports FAILED + error accurately */
    mupix_svc_info_t snap[4];
    TEST_ASSERT_EQ(svcmgr_snapshot(&mgr, snap, 4), 1u, "snapshot count == 1");
    TEST_ASSERT_EQ(snap[0].state, SVC_STATE_FAILED, "snapshot reports FAILED");
    TEST_ASSERT_EQ(snap[0].restarts, 3u, "snapshot reports 3 restarts");
    TEST_ASSERT_EQ(snap[0].last_error, SVC_ERR_BUDGET_EXHAUSTED, "snapshot reports budget error");

    /* Admin start resets budget; running healthy past window_ms allows fresh restarts */
    t += 20000;
    TEST_ASSERT_EQ(svcmgr_cmd_start(&mgr, "flaky", t), 0, "admin start recovers FAILED service");
    svcmgr_handle_ready(&mgr, 0, 5, 1, t + 10);
    t += 6000; /* longer than window_ms */
    svcmgr_on_child_exit(&mgr, mgr.services[id].pid, 1, t);
    TEST_ASSERT_EQ(mgr.services[id].state, SVC_STATE_BACKOFF, "crashed after healthy window -> restarts");
    TEST_ASSERT_EQ(os.audit_restart, 4, "post-recovery restart is audited");
}

static void test_publication_failure(void)
{
    TEST_BEGIN("Publication failures never release dependent services");
    const char *profile =
        "[service]\nname=first\nexec=/first\npublish=first\nproto=ipc2\nrestart=never\n"
        "[service]\nname=second\nexec=/second\nrequires=first\nproto=pipe\n";
    mock_os_t os;
    svcmgr_t mgr;
    mock_init(&os);
    os.fail_publish = 1;
    svcmgr_init(&mgr, &mock_ops, &os);
    TEST_ASSERT_EQ(svcmgr_parse_profile(&mgr, profile, strlen(profile)), 2, "profile parsed");
    svcmgr_step(&mgr, 0);
    TEST_ASSERT_EQ(svcmgr_handle_ready(&mgr, 0, 1, 1, 10), -1, "failed publish rejects READY");
    svcmgr_step(&mgr, 11);
    TEST_ASSERT_EQ(mgr.services[0].state, SVC_STATE_STOPPING, "failed publisher stopping");
    TEST_ASSERT_EQ(mgr.services[1].state, SVC_STATE_WAITING, "dependent remains waiting");
    svcmgr_on_child_exit(&mgr, mgr.services[0].pid, 137, 12);
    TEST_ASSERT_EQ(os.open_fds, 0, "failed publication releases all handles");
}

static void test_start_waiting_child(void)
{
    TEST_BEGIN("Wake a stopped dependency without spawning its waiting child twice");
    mock_os_t os;
    svcmgr_t mgr;
    mock_init(&os);
    svcmgr_init(&mgr, &mock_ops, &os);
    const char profile[] =
        "[service]\nname=con\nexec=/con\nproto=console\n"
        "[service]\nname=app\nexec=/app\nproto=session\nrequires=con\n";
    TEST_ASSERT_EQ(svcmgr_parse_profile(&mgr, profile, strlen(profile)), 2, "parsed");
    svcmgr_validate(&mgr);
    svcmgr_cmd_stop(&mgr, "con", 0);
    svcmgr_cmd_start(&mgr, "app", 1);
    TEST_ASSERT_EQ(mgr.services[1].generation, 1, "one session generation");
    TEST_ASSERT_EQ(os.next_pid, 102, "no orphan PID");
    svcmgr_cmd_stop(&mgr, "con", 2);
    svcmgr_on_child_exit(&mgr, mgr.services[1].pid, 0, 3);
    svcmgr_step(&mgr, 4);
    svcmgr_on_child_exit(&mgr, mgr.services[0].pid, 0, 5);
    svcmgr_cmd_restart(&mgr, "app", 6);
    TEST_ASSERT_EQ(mgr.services[1].state, SVC_STATE_READY, "restart wakes stopped dependencies");
}

static void test_profile_limits(void)
{
    TEST_BEGIN("Reject truncated fields and isolate conflicting publications");
    svcmgr_t mgr;
    const char *keys[] = {"name", "exec", "args", "requires", "publish"};
    const int sizes[] = {SVC_NAME_MAX, SVC_PATH_MAX - 1, SVC_ARGS_MAX, SVC_NAME_MAX, SVC_PUB_MAX};
    char profile[300];
    for (unsigned i = 0; i < sizeof(keys)/sizeof(keys[0]); i++)
    {
        svcmgr_init(&mgr, NULL, NULL);
        snprintf(profile, sizeof(profile), "[service]\nname=x\nexec=/x\n%s=%0*d\n",
                 keys[i], sizes[i], 1);
        TEST_ASSERT_EQ(svcmgr_parse_profile(&mgr, profile, strlen(profile)), -1, keys[i]);
    }
    const char bad[] = "[service]\nname=x\nexec=/x\0y";
    svcmgr_init(&mgr, NULL, NULL);
    TEST_ASSERT_EQ(svcmgr_parse_profile(&mgr, bad, sizeof(bad)-1), -1, "embedded NUL");
    const char conflicts[] =
        "[service]\nname=a\nexec=/a\npublish=fs\n"
        "[service]\nname=b\nexec=/b\npublish=fs\n"
        "[service]\nname=c\nexec=/c\nrequires=b\n"
        "[service]\nname=d\nexec=/d\npublish=svc\n"
        "[service]\nname=e\nexec=/e\nproto=session\npublish=bad\n"
        "[service]\nname=f\nexec=/f\npublish=independent\n"
        "[service]\nname=g\nexec=/g\nproto=ipc2\nargs=a b c d e f g h i j k\n";
    svcmgr_init(&mgr, NULL, NULL);
    TEST_ASSERT_EQ(svcmgr_parse_profile(&mgr, conflicts, strlen(conflicts)), 7, "parsed");
    TEST_ASSERT_EQ(svcmgr_validate(&mgr), 6, "publication conflicts or excessive arguments");
    TEST_ASSERT_EQ(mgr.services[2].last_error, SVC_ERR_MISSING_DEP, "dependent isolated");
    TEST_ASSERT_EQ(mgr.services[5].state, SVC_STATE_WAITING, "healthy service unaffected");
}

static void test_remove_service(void)
{
    TEST_BEGIN("Remove a service before boot keeps ids dense");
    svcmgr_t mgr;
    const char profile[] =
        "[service]\nname=a\nexec=/a\n"
        "[service]\nname=b\nexec=/b\nrequires=c\n"
        "[service]\nname=c\nexec=/c\n";

    svcmgr_init(&mgr, NULL, NULL);
    TEST_ASSERT_EQ(svcmgr_parse_profile(&mgr, profile, strlen(profile)), 3,
                   "parsed");
    TEST_ASSERT_EQ(svcmgr_remove(&mgr, "b"), 0, "remove b");
    TEST_ASSERT_EQ(mgr.count, 2, "count shrinks");
    TEST_ASSERT_EQ(svcmgr_find(&mgr, "b"), -1, "b is gone");
    TEST_ASSERT_EQ(svcmgr_find(&mgr, "c"), 1, "c shifted to index 1");
    TEST_ASSERT_EQ(mgr.services[1].id, 1, "id renumbered");
    TEST_ASSERT_EQ(svcmgr_remove(&mgr, "b"), -1, "second remove fails");
    TEST_ASSERT_EQ(svcmgr_validate(&mgr), 0, "remaining services validate");
}

int main(void)
{
    test_start_waiting_child();
    test_profile_limits();
    test_remove_service();
    test_svc_ipc_abi();
    test_publication_failure();
    test_parse_real_profiles();
    test_invalid_chains_isolated();
    test_boot_order_and_session_isolation();
    test_exec_error_timeout_and_stale_ready();
    test_reverse_stop_and_crash_cascade();
    test_restart_budget_and_window();

    printf("\nService Manager host tests: %d passed, %d failed\n",
           tests_passed, tests_failed);
    return tests_failed ? 1 : 0;
}
