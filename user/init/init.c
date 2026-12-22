// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/init/init.c - Default init and service manager (MUPIX 0.7-B).
 *
 * Unlike 0.6 init (which exec'd into shell), this init stays alive:
 *   - Loads the declarative boot profile from /services.conf (with a
 *     built-in default fallback if the file is absent).
 *   - Validates service dependencies (cycles / missing mandatory deps) and
 *     isolates invalid chains while letting healthy services boot.
 *   - Owns all system service lifecycles (console, block, fs, net, proc,
 *     plus native IPC v2 services) and launches the interactive session
 *     (shell or display server) as a separate supervised child process.
 *   - Killing or exiting the shell respawns a fresh session without touching
 *     any running service PID.
 *   - Reaps all exited children and reparented orphans via waitpid(WNOHANG).
 *   - Serves IPC v2 administrative & readiness calls at /services/svc.
 */
#include <display.h>
#include <device.h>
#include <drv_ipc.h>
#include <errno.h>
#include <fcntl.h>
#include <fsclient.h>
#include <ipc.h>
#include <log.h>
#include <log_client.h>
#include <log_service.h>
#include <log_shared.h>
#include <mupix_ids.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <svc_ipc.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "svcmgr.h"
#include "registry.h"
#include "policy.h"
#include "rootmount.h"
#include "shutdown.h"

#define INIT_FD_LIMIT      MUPIX_FD_MAX
#define INIT_MAX_DRV_PROCS 32
#define PROFILE_MAX_BYTES  4096

typedef struct init_drv_proc
{
    uint8_t  in_use;
    uint8_t  exited;
    int32_t  pid;
    int32_t  exit_status;
    int32_t  stop_fd;
    uint32_t dev_id;
    uint32_t dev_gen;
    uint32_t owner_gen;
    char     exec_path[SVC_DRV_EXEC_MAX];
} init_drv_proc_t;

static svcmgr_t g_mgr;
static int g_ctl_ep = -1;
static int g_registry_client = -1;

/* logd storage attachment (log_storage_step) and shutdown bookkeeping. */
static int g_log_storage_pid = -1;
static uint64_t g_log_storage_retry_ms;
static int g_shutdown_done;

/*
 * /services/log and its shared ring outlive every logd instance (plan 00
 * L7, plan 03 §3.7): init owns the endpoint object and the shared state, a
 * logd instance only borrows a RECV handle.  A crashed logd therefore
 * leaves queued messages and stored records intact for its successor.
 */
static int g_log_ep = -1;
static int g_log_shared = -1;

static int endpoint_status(int fd)
{
    return fcntl(fd, F_ENDPOINT_STATUS, 0) < 0 ? -errno : 0;
}

static void release_endpoint(int fd)
{
    close(fd);
}

static registry_t g_registry = {
    .status = endpoint_status,
    .release = release_endpoint,
};
static void *g_list_window = 0;

/*
 * Hardware input forwarding (consrv -> display terminal).
 *
 * consrv is the only consumer of the kernel's unified input queue on every
 * boot.  When a display terminal runs, consrv translates each key event with
 * its live keymap and writes the bytes into this pipe; dispsrv reads them and
 * feeds its libtty with tty_input() instead of reading the hardware itself.
 * init creates the pipe before the services start and keeps both ends so a
 * supervised restart can re-inherit the same channel; the write end is
 * non-blocking in consrv, which drops (and counts) bytes when the display
 * terminal is not draining.
 */
static int g_input_fwd[2] = { -1, -1 };
/* Terminal wiring of a session: which service it speaks to and its
 * generation.  source < 0 means the inherited kernel console; fixed marks
 * a display-demo session that must never be rewired. */
static struct {
    uint32_t generation;
    int source;
    int fixed;
} g_session_console[SVC_MAX_SERVICES];
static init_drv_proc_t g_drv_procs[INIT_MAX_DRV_PROCS];

/* Declarative service and device policy files (Auth-A A10). */
static policy_table_t g_policy;

/*
 * Token handle installed by ops_spawn (or the driver spawner) for the
 * child that is about to exec.  The child applies it right before exec;
 * close_fds_except keeps it open until then.
 */
static int g_spawn_token_fd = -1;

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static uint64_t monotonic_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0 || ts.tv_sec < 0)
        return 0;
    /* Keep division 32-bit so i386 never pulls a new 64-bit udiv helper. */
    return (uint64_t)ts.tv_sec * 1000ULL +
           (uint64_t)((uint32_t)ts.tv_nsec / 1000000u);
}

static void init_log(void *ctx, const char *msg)
{
    (void)ctx;
    if (!msg)
        return;
    printf("[init] %s\n", msg);
}

/*
 * Structured audit records for the service manager (plan 00 L12).  The
 * console line above is unchanged; this mirrors crashes and restarts into
 * logd.  The client uses init's own endpoint handle, which outlives every
 * logd instance, so a logd restart needs no reopen here.
 */
static log_service_t g_audit_log;

static void init_audit(void *ctx, const char *name, uint32_t generation,
                       uint16_t event_id, int32_t error, const char *detail)
{
    (void)ctx;

    if (!g_audit_log.active)
    {
        const int lidx = svcmgr_find(&g_mgr, "logd");
        if (lidx < 0 || g_mgr.services[lidx].client_ep_fd < 0)
            return;
        if (log_service_open_ep(&g_audit_log, "init",
                                g_mgr.services[lidx].client_ep_fd) < 0)
            return;
    }

    (void)log_service_event(&g_audit_log, event_id, error, "%s (gen %u): %s",
                            name ? name : "?", (unsigned)generation,
                            detail ? detail : "");
}

/* Normalize profile entries to root paths on all architectures. */
static const char *resolve_exec_path(const char *path, char buf[SVC_PATH_MAX])
{
    if (!path || !*path)
        return path;
    if (path[0] == '/')
        return path;
    buf[0] = '/';
    size_t i = 0;
    while (i + 2 < SVC_PATH_MAX && path[i])
    {
        buf[i + 1] = path[i];
        i++;
    }
    buf[i + 1] = '\0';
    return buf;
}

static void close_fds_except(int keep0, int keep1, int keep2, int keep3,
                             int keep4)
{
    /* Only the child exports this capability. Init never calls itself. */
    service_set_registry(g_registry_client);
    for (int fd = 3; fd < INIT_FD_LIMIT; fd++)
    {
        if (fd == g_registry_client || fd == keep0 || fd == keep1 ||
            fd == keep2 || fd == keep3 || fd == keep4 ||
            fd == g_spawn_token_fd)
            continue;
        close(fd);
    }
}

static void mark_cloexec(int fd)
{
    if (fd >= 0)
        fcntl(fd, F_SETFD, FD_CLOEXEC);
}

/* Read at most @cap-1 bytes of @path; returns the length, -1 on error or
 * -2 when the file is larger than the buffer (never a silent truncation). */
static int read_file_all(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY);
    size_t total = 0;

    if (fd < 0)
        return -1;
    while (total + 1 < cap)
    {
        const int n = read(fd, buf + total, cap - 1 - total);
        if (n < 0)
        {
            close(fd);
            return -1;
        }
        if (n == 0)
            break;
        total += (size_t)n;
    }
    if (total + 1 == cap)
    {
        char extra;

        const int n = read(fd, &extra, 1);
        if (n != 0)
        {
            close(fd);
            return n < 0 ? -1 : -2;
        }
    }
    close(fd);
    buf[total] = '\0';
    return (int)total;
}

/*
 * Policy-file protection (Auth-A A11).  The policy files decide every
 * service's identity and capability set, so they belong to the boot
 * identity and carry no write bit.  A writable policy on a writable root
 * would let a capless service rewrite its own policy and self-grant on the
 * next boot, so init verifies ownership and mode BEFORE parsing and
 * refuses (FATAL, fail closed) when the check fails.
 *
 * MUPIXFS serves the initrd with the root mount's shared 0555 descriptor,
 * so a trusted file is tightened to 0444 here.  A provider that cannot
 * change metadata is still acceptable when no write bit is set.
 */
static int policy_file_trusted(const char *path)
{
    struct mupix_stat st;

    if (stat(path, &st) < 0)
        return -1; /* absent: the caller decides what that means */

    if (!policy_meta_trusted((uid_t)st.uid, (uint16_t)st.mode))
    {
        printf("[init] FATAL: %s owner=%u mode=0%o: refusing to apply policy\n",
               path, (unsigned)st.uid, (unsigned)(st.mode & 07777u));
        return -1;
    }

    if ((st.mode & 07777u) != 0444u)
        (void)chmod(path, 0444u);

    if (stat(path, &st) < 0 ||
        !policy_meta_trusted((uid_t)st.uid, (uint16_t)st.mode))
    {
        printf("[init] FATAL: %s: policy mode verification failed\n", path);
        return -1;
    }
    return 0;
}

/* A policy directory a service could write would let it replace the file
 * even when the file itself is 0444. */
static int policy_dir_trusted(const char *path)
{
    struct mupix_stat st;

    if (stat(path, &st) < 0)
        return 0; /* no directory: the file read below reports it */
    if (st.uid != (uint32_t)MUPIX_UID_BOOT || (st.mode & 0022u) != 0)
    {
        printf("[init] FATAL: %s owner=%u mode=0%o: refusing to apply policy\n",
               path, (unsigned)st.uid, (unsigned)(st.mode & 07777u));
        return -1;
    }
    return 0;
}

/*
 * Load /etc/mupix/services.policy and /etc/mupix/devices.policy from the
 * initrd and apply the device rules.  The service table is consumed at
 * spawn time.  A missing file leaves the table empty: every service then
 * gets a fail-closed token with no capabilities (never init's set).
 */
static void load_policies(void)
{
    /* Static: the user stack is 16 KiB and the policy file may grow. */
    static char buf[POLICY_TEXT_MAX];
    int n;
    const int dir_ok = policy_dir_trusted("/etc/mupix") == 0;

    n = read_file_all("/etc/mupix/services.policy", buf, sizeof(buf));
    if (n == -2)
    {
        g_policy.service_count = 0;
        init_log(0, "FATAL: services.policy too large; services get no caps");
    }
    else if (n < 0)
        init_log(0, "no /etc/mupix/services.policy; services get no caps");
    else if (!dir_ok || policy_file_trusted("/etc/mupix/services.policy") < 0)
    {
        g_policy.service_count = 0;
        init_log(0, "FATAL: policy rejected; services get no caps");
    }
    else if (policy_parse_services(&g_policy, buf, (size_t)n) < 0)
    {
        g_policy.service_count = 0;
        init_log(0, "invalid /etc/mupix/services.policy; no service caps");
    }
    else
    {
        init_log(0, "loaded /etc/mupix/services.policy");
    }

    n = read_file_all("/etc/mupix/devices.policy", buf, sizeof(buf));
    if (n == -2)
    {
        g_policy.device_count = 0;
        init_log(0, "FATAL: devices.policy too large; nodes keep kernel DAC");
        return;
    }
    if (n < 0)
        return;
    if (!dir_ok || policy_file_trusted("/etc/mupix/devices.policy") < 0)
    {
        g_policy.device_count = 0;
        init_log(0, "FATAL: device policy rejected; nodes keep kernel DAC");
        return;
    }
    if (policy_parse_devices(&g_policy, buf, (size_t)n) < 0)
    {
        g_policy.device_count = 0;
        init_log(0, "invalid /etc/mupix/devices.policy");
        return;
    }
    for (uint32_t i = 0; i < g_policy.device_count; i++)
    {
        const device_policy_t *d = &g_policy.devices[i];
        const int rc = device_set_security(d->match, d->uid, d->gid, d->mode);

        /* No device of that class on this machine is not an error. */
        if (rc < 0 && errno != ENOENT)
            init_log(0, "device policy rule did not apply");
    }
}

static const service_policy_t *service_policy_for(const char *name)
{
    return policy_find_service(&g_policy, name);
}

static uint32_t service_endpoint_mode(const char *name)
{
    const service_policy_t *p = service_policy_for(name);

    return p ? p->endpoint_mode : 0600u;
}

/*
 * Mint the ONE_SHOT token a service is born with.  A service without a
 * policy entry still gets a token -- same identity as init, no
 * capabilities -- so no child can ever inherit init's authority.
 */
static int service_token_open(const char *name)
{
    const service_policy_t *p = service_policy_for(name);
    cred_spec_t spec;
    cred_info_t self;

    memset(&spec, 0, sizeof(spec));
    if (getcred(&self) < 0)
        return -1;

    if (!p)
    {
        spec.uid = self.uid;
        spec.euid = self.euid;
        spec.suid = self.suid;
        spec.gid = self.gid;
        spec.egid = self.egid;
        spec.sgid = self.sgid;
        spec.ngroups = self.ngroups;
        for (uint32_t i = 0; i < self.ngroups && i < NGROUPS_MAX; i++)
            spec.groups[i] = self.groups[i];
        return token_create(&spec, TOKEN_ONE_SHOT, 0);
    }

    spec.uid = p->uid;
    spec.euid = p->uid;
    spec.suid = p->uid;
    spec.gid = p->gid;
    spec.egid = p->gid;
    spec.sgid = p->gid;
    spec.ngroups = p->ngroups;
    for (uint32_t i = 0; i < p->ngroups && i < NGROUPS_MAX; i++)
        spec.groups[i] = p->groups[i];
    spec.permitted = p->caps;
    spec.effective = p->caps;
    spec.inheritable = p->inherit;
    return token_create(&spec, TOKEN_ONE_SHOT, 0);
}

/* Child side, right before exec: become the service credential. */
static void apply_spawn_token(void)
{
    if (g_spawn_token_fd < 0)
        return;
    if (token_apply(g_spawn_token_fd) < 0)
        exit(127);
    close(g_spawn_token_fd);
    g_spawn_token_fd = -1;
}

/* True when the service's exec path names @name (with or without a leading
 * directory).  Used to give the console and display services their ends of
 * the hardware input forwarding pipe. */
static int exec_named(const svc_entry_t *svc, const char *name)
{
    const char *base = svc->spec.exec_path;

    for (const char *p = base; *p; p++)
        if (*p == '/')
            base = p + 1;
    return strcmp(base, name) == 0;
}

/* The display server inherits the display capability init got at fd 3. */
static int keep_display_for(const svc_entry_t *svc)
{
    return exec_named(svc, "dispsrv") ? MUPIX_DISPLAY_FD : -1;
}

/*
 * The end of the hardware input forwarding pipe this service inherits:
 * consrv writes translated input bytes, dispsrv reads them.  -1 when no
 * display terminal runs, and then consrv feeds its own tty as usual.
 */
static int input_fwd_for(const svc_entry_t *svc)
{
    if (g_input_fwd[0] < 0)
        return -1;
    if (exec_named(svc, "consrv"))
        return g_input_fwd[1];
    if (exec_named(svc, "dispsrv"))
        return g_input_fwd[0];
    return -1;
}

/*
 * Collect a child's exec outcome from the CLOEXEC fail pipe.
 * Returns 0 when exec succeeded (the child's write end closed at execve)
 * and 1 when it failed: the child wrote "X", or the read hit an error.
 * EINTR is retried; any other error counts as failure, never as success.
 */
static int exec_failed(int fd)
{
    char b;

    for (;;)
    {
        errno = 0;
        const int n = read(fd, &b, 1);
        if (n == 0)
            return 0;
        if (n > 0)
            return 1;
        if (errno != EINTR)
            return 1;
    }
}

static int reserve_list_window(void)
{
    void *hint = mmap(0, SVC_LIST_BUF_SZ, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (hint == MAP_FAILED)
        return -1;
    if (munmap(hint, SVC_LIST_BUF_SZ) < 0)
        return -1;
    g_list_window = hint;
    return 0;
}

/* ------------------------------------------------------------------ */
/* OS operations vtable for svcmgr_t                                   */
/* ------------------------------------------------------------------ */

static int ops_publish(void *ctx, svc_entry_t *svc)
{
    (void)ctx;
    if (!svc || svc->client_ep_fd < 0)
        return -EINVAL;
    unsigned rights = ACCESS_IPC_CALL;
    if (svc->spec.proto == SVC_PROTO_CONSOLE)
        rights = ACCESS_WRITE;
    else if (strcmp(svc->spec.publish_name, LOG_SERVICE_NAME) == 0)
        rights = ACCESS_IPC_CALL | ACCESS_IPC_SEND; /* LOG_WRITE is one-way */
    return registry_publish(&g_registry, svc->spec.publish_name, svc->client_ep_fd,
                            rights, svc->spec.proto_version, getpid(), 0,
                            &svc->registration);
}

static void ops_unpublish(void *ctx, svc_entry_t *svc)
{
    (void)ctx;
    if (!svc || !svc->spec.publish_name[0])
        return;
    registry_remove(&g_registry, svc->spec.publish_name, getpid(), svc->registration);
    svc->registration = 0;
}

static int ops_signal(void *ctx, int pid, int sig)
{
    (void)ctx;
    if (pid <= 0)
        return -1;
    return kill(pid, sig);
}

static void ops_cleanup_fds(void *ctx, svc_entry_t *svc)
{
    (void)ctx;
    if (!svc)
        return;
    if (svc->client_ep_fd >= 0)
    {
        close(svc->client_ep_fd);
        svc->client_ep_fd = -1;
    }
    if (svc->aux_ep_fd >= 0)
    {
        close(svc->aux_ep_fd);
        svc->aux_ep_fd = -1;
    }
    if (svc->ready_pipe_fd >= 0)
    {
        close(svc->ready_pipe_fd);
        svc->ready_pipe_fd = -1;
    }
}

static int ops_poll_ready(void *ctx, svc_entry_t *svc)
{
    (void)ctx;
    if (!svc || svc->ready_pipe_fd < 0)
        return -1;

    char ch = 0;
    errno = 0;
    const int n = read(svc->ready_pipe_fd, &ch, 1);
    if (n == 1)
    {
        close(svc->ready_pipe_fd);
        svc->ready_pipe_fd = -1;
        return (ch == 'R') ? 1 : -1;
    }
    if (n == 0)
    {
        close(svc->ready_pipe_fd);
        svc->ready_pipe_fd = -1;
        return -1; /* EOF before ready */
    }
    if (errno == EAGAIN)
        return 0; /* still starting */

    close(svc->ready_pipe_fd);
    svc->ready_pipe_fd = -1;
    return -1;
}

/* All service protocols have a fixed prefix followed by profile arguments.
 * The parser bounds spec.args. Keep one slot free for the argv terminator. */
static void exec_service(const svc_entry_t *svc, const char *path,
                         char *argv[SVC_ARGV_CAP], int argc)
{
    char extra[SVC_ARGS_MAX];

    /* Child side of a spawn: switch to the service token before exec. */
    apply_spawn_token();

    strcpy(extra, svc->spec.args);
    char *p = extra;
    while (*p)
    {
        while (*p == ' ' || *p == '\t')
            p++;
        if (!*p)
            break;
        if (argc + 1 >= (int)SVC_ARGV_CAP)
            return;
        argv[argc++] = p;
        while (*p && *p != ' ' && *p != '\t')
            p++;
        if (*p)
            *p++ = '\0';
    }
    argv[argc] = NULL;
    execve(path, argv, 0);
}

static int spawn_console_service(svc_entry_t *svc, const char *exec_path)
{
    int out_ep = -1, in_ep = -1, client_out = -1, srv_in = -1;
    int fail_pipe[2] = { -1, -1 };
    const int keep_display = keep_display_for(svc);

    const uint32_t ep_mode = service_endpoint_mode(svc->spec.name);
    out_ep = endpoint_create_mode(ep_mode);
    in_ep = out_ep >= 0 ? endpoint_create_mode(ep_mode) : -1;
    /*
     * consrv owns the SOLE IPC_RECV handle on out_ep so if consrv crashes,
     * out_ep immediately dies (-EPIPE) instead of blocking clients.
     * Conversely, consrv sends keys on srv_in (WRITE|SEND) while
     * init/sessions hold in_ep to receive keys; consrv also holds IPC_RECV
     * on srv_in so fd 0 can carry terminal control calls.
     */
    client_out = out_ep >= 0
                     ? cap_restrict(out_ep, ACCESS_WRITE | ACCESS_IPC_SEND |
                                                ACCESS_IPC_CALL |
                                                ACCESS_TRANSFER)
                     : -1;
    /*
     * IPC_CALL lets sessions run terminal control calls (tcgetattr and the
     * winsize ioctls, libc/src/console.c) on their console fds; consrv
     * needs IPC_RECV on the input endpoint to answer calls sent on fd 0.
     * Ordinary output/input stays one-way.
     */
    srv_in = in_ep >= 0
                 ? cap_restrict(in_ep, ACCESS_WRITE | ACCESS_IPC_SEND |
                                           ACCESS_IPC_RECV)
                 : -1;

    if (client_out < 0 || srv_in < 0 || pipe2(fail_pipe, 0) < 0)
    {
        if (fail_pipe[0] >= 0) { close(fail_pipe[0]); close(fail_pipe[1]); }
        if (client_out >= 0) close(client_out);
        if (srv_in >= 0) close(srv_in);
        if (out_ep >= 0) close(out_ep);
        if (in_ep >= 0) close(in_ep);
        return -SVC_ERR_EXEC;
    }
    mark_cloexec(fail_pipe[1]);

    const int pid = fork();
    if (pid == 0)
    {
        char out_arg[16], in_arg[16], fwd_arg[24];
        char *args[SVC_ARGV_CAP];
        int argc = 0;
        const int fwd = input_fwd_for(svc);

        close_fds_except(out_ep, srv_in, fail_pipe[1], keep_display, fwd);
        itoa(out_ep, out_arg);
        itoa(srv_in, in_arg);
        args[argc++] = (char *)svc->spec.name;
        args[argc++] = out_arg;
        args[argc++] = in_arg;
        if (fwd >= 0)
        {
            /* init marked its copies CLOEXEC; this one must survive exec. */
            fcntl(fwd, F_SETFD, 0);
            if (fwd == g_input_fwd[1])
            {
                static const char opt[] = "--forward-fd=";
                size_t n = 0;

                while (opt[n])
                {
                    fwd_arg[n] = opt[n];
                    n++;
                }
                itoa(fwd, fwd_arg + n);
            }
            else
            {
                itoa(fwd, fwd_arg);
            }
            args[argc++] = fwd_arg;
        }
        exec_service(svc, exec_path, args, argc);
        write(fail_pipe[1], "X", 1);
        exit(127);
    }

    close(fail_pipe[1]);
    close(out_ep);
    close(srv_in);

    if (pid < 0)
    {
        close(fail_pipe[0]);
        close(client_out);
        close(in_ep);
        return -SVC_ERR_EXEC;
    }

    const int exec_err = exec_failed(fail_pipe[0]);
    close(fail_pipe[0]);

    if (exec_err)
    {
        int st = 0;
        waitpid(pid, &st, 0);
        close(client_out);
        close(in_ep);
        return -SVC_ERR_EXEC;
    }

    mark_cloexec(client_out);
    mark_cloexec(in_ep);
    svc->pid = pid;
    svc->client_ep_fd = client_out;
    svc->aux_ep_fd = in_ep;
    return 0;
}

static int spawn_pipe_service(svc_entry_t *svc, const char *exec_path)
{
    int ep = -1, client_ep = -1;
    int fail_pipe[2] = { -1, -1 };
    int ready_pipe[2] = { -1, -1 };

    ep = endpoint_create_mode(service_endpoint_mode(svc->spec.name));
    /*
     * Keep only a non-RECV client handle in init: the server holds the sole
     * IPC_RECV capability so server death immediately wakes clients (-EPIPE)
     * and the registry drops the dead client capability on its next sweep.
     */
    client_ep = ep >= 0
                    ? cap_restrict(ep, ACCESS_IPC_CALL | ACCESS_TRANSFER)
                    : -1;

    if (client_ep < 0 || pipe2(fail_pipe, 0) < 0 || pipe2(ready_pipe, 0) < 0)
    {
        if (fail_pipe[0] >= 0) { close(fail_pipe[0]); close(fail_pipe[1]); }
        if (ready_pipe[0] >= 0) { close(ready_pipe[0]); close(ready_pipe[1]); }
        if (client_ep >= 0) close(client_ep);
        if (ep >= 0) close(ep);
        return -SVC_ERR_EXEC;
    }
    mark_cloexec(fail_pipe[1]);

    const int pid = fork();
    if (pid == 0)
    {
        char ep_arg[16], ready_arg[16];
        char *args[SVC_ARGV_CAP];
        int argc = 0;

        close_fds_except(ep, ready_pipe[1], fail_pipe[1], -1, -1);
        itoa(ep, ep_arg);
        itoa(ready_pipe[1], ready_arg);
        args[argc++] = (char *)svc->spec.name;
        args[argc++] = ep_arg;
        args[argc++] = ready_arg;
        exec_service(svc, exec_path, args, argc);
        write(fail_pipe[1], "X", 1);
        exit(127);
    }

    close(fail_pipe[1]);
    close(ready_pipe[1]);
    close(ep);

    if (pid < 0)
    {
        close(fail_pipe[0]);
        close(ready_pipe[0]);
        close(client_ep);
        return -SVC_ERR_EXEC;
    }

    const int exec_err = exec_failed(fail_pipe[0]);
    close(fail_pipe[0]);

    if (exec_err)
    {
        int st = 0;
        waitpid(pid, &st, 0);
        close(ready_pipe[0]);
        close(client_ep);
        return -SVC_ERR_EXEC;
    }

    int fl = fcntl(ready_pipe[0], F_GETFL, 0);
    if (fl >= 0)
        fcntl(ready_pipe[0], F_SETFL, fl | O_NONBLOCK);
    mark_cloexec(ready_pipe[0]);
    mark_cloexec(client_ep);

    svc->pid = pid;
    svc->client_ep_fd = client_ep;
    svc->ready_pipe_fd = ready_pipe[0];
    return 0;
}

/*
 * The log service is special: init keeps the endpoint object and the shared
 * ring for its own lifetime, and every logd generation gets a RECV handle
 * plus the shared object.  Closing the last RECV handle would mark the
 * endpoint dead and discard queued messages, so init never gives its own
 * handle away (plan 00 L7, plan 03 §3.7).
 */
static int spawn_log_service(svc_entry_t *svc, const char *exec_path)
{
    int fail_pipe[2] = { -1, -1 };
    int recv_fd = -1, call_fd = -1;

    if (g_log_ep < 0)
    {
        g_log_ep = endpoint_create_mode(service_endpoint_mode(svc->spec.name));
        if (g_log_ep >= 0)
            g_log_shared = shm_create((unsigned)sizeof(logd_shared_t));
    }
    if (g_log_ep >= 0 && g_log_shared < 0)
        g_log_shared = shm_create((unsigned)sizeof(logd_shared_t));
    if (g_log_ep < 0 || g_log_shared < 0)
        return -SVC_ERR_EXEC;

    recv_fd = cap_restrict(g_log_ep, ACCESS_IPC_RECV);
    call_fd = cap_restrict(g_log_ep,
                           ACCESS_IPC_CALL | ACCESS_IPC_SEND | ACCESS_TRANSFER);
    if (recv_fd < 0 || call_fd < 0 || pipe2(fail_pipe, 0) < 0)
    {
        if (fail_pipe[0] >= 0) { close(fail_pipe[0]); close(fail_pipe[1]); }
        if (recv_fd >= 0) close(recv_fd);
        if (call_fd >= 0) close(call_fd);
        return -SVC_ERR_EXEC;
    }
    mark_cloexec(fail_pipe[1]);

    const int pid = fork();
    if (pid == 0)
    {
        char recv_arg[16], ctl_arg[16], id_arg[16], gen_arg[16], shm_arg[16];
        char *args[SVC_ARGV_CAP];
        int argc = 0;

        close_fds_except(recv_fd, g_log_shared, fail_pipe[1], -1, -1);
        itoa(recv_fd, recv_arg);
        itoa(g_registry_client, ctl_arg);
        itoa((int)svc->id, id_arg);
        itoa((int)svc->generation, gen_arg);
        itoa(g_log_shared, shm_arg);
        args[argc++] = (char *)svc->spec.name;
        args[argc++] = recv_arg;
        args[argc++] = ctl_arg;
        args[argc++] = id_arg;
        args[argc++] = gen_arg;
        args[argc++] = shm_arg;
        exec_service(svc, exec_path, args, argc);
        write(fail_pipe[1], "X", 1);
        exit(127);
    }

    close(fail_pipe[1]);
    close(recv_fd);

    if (pid < 0)
    {
        close(fail_pipe[0]);
        close(call_fd);
        return -SVC_ERR_EXEC;
    }

    const int exec_err = exec_failed(fail_pipe[0]);
    close(fail_pipe[0]);

    if (exec_err)
    {
        int st = 0;
        waitpid(pid, &st, 0);
        close(call_fd);
        return -SVC_ERR_EXEC;
    }

    mark_cloexec(call_fd);
    svc->pid = pid;
    svc->client_ep_fd = call_fd;
    return 0;
}

static int spawn_ipc2_service(svc_entry_t *svc, const char *exec_path)
{
    int ep = -1, client_ep = -1;
    int fail_pipe[2] = { -1, -1 };

    ep = endpoint_create_mode(service_endpoint_mode(svc->spec.name));
    client_ep = ep >= 0
                    ? cap_restrict(ep, ACCESS_IPC_CALL | ACCESS_TRANSFER)
                    : -1;
    if (client_ep < 0 || pipe2(fail_pipe, 0) < 0)
    {
        if (fail_pipe[0] >= 0) { close(fail_pipe[0]); close(fail_pipe[1]); }
        if (client_ep >= 0) close(client_ep);
        if (ep >= 0) close(ep);
        return -SVC_ERR_EXEC;
    }
    mark_cloexec(fail_pipe[1]);

    const int pid = fork();
    if (pid == 0)
    {
        char ep_arg[16], ctl_arg[16], id_arg[16], gen_arg[16];
        char *args[SVC_ARGV_CAP];
        int argc = 0;

        close_fds_except(ep, fail_pipe[1], -1, -1, -1);
        itoa(ep, ep_arg);
        itoa(g_registry_client, ctl_arg);
        itoa((int)svc->id, id_arg);
        itoa((int)svc->generation, gen_arg);
        args[argc++] = (char *)svc->spec.name;
        args[argc++] = ep_arg;
        args[argc++] = ctl_arg;
        args[argc++] = id_arg;
        args[argc++] = gen_arg;
        exec_service(svc, exec_path, args, argc);
        write(fail_pipe[1], "X", 1);
        exit(127);
    }

    close(fail_pipe[1]);
    close(ep);

    if (pid < 0)
    {
        close(fail_pipe[0]);
        close(client_ep);
        return -SVC_ERR_EXEC;
    }

    const int exec_err = exec_failed(fail_pipe[0]);
    close(fail_pipe[0]);

    if (exec_err)
    {
        int st = 0;
        waitpid(pid, &st, 0);
        close(client_ep);
        return -SVC_ERR_EXEC;
    }

    mark_cloexec(client_ep);
    svc->pid = pid;
    svc->client_ep_fd = client_ep;
    return 0;
}

static int spawn_session_service(svc_entry_t *svc, const char *exec_path)
{
    int fail_pipe[2] = { -1, -1 };
    int con_in = -1, con_out = -1;
    int keep_display = -1;
    int source = -1;

    /*
     * Route session stdin/stdout/stderr through the display terminal when
     * it is READY (it owns the session console), otherwise through consrv's
     * kernel console.  The display service is started first because boot
     * services settle before any session is spawned.
     */
    const int didx = svcmgr_find(&g_mgr, "display");
    if (didx >= 0 && g_mgr.services[didx].state == SVC_STATE_READY)
        source = didx;
    else
        source = svcmgr_find(&g_mgr, "console");

    if (source >= 0 && g_mgr.services[source].state == SVC_STATE_READY)
    {
        con_in = g_mgr.services[source].aux_ep_fd;
        con_out = g_mgr.services[source].client_ep_fd;
    }
    else
    {
        source = -1;
    }

#if CONFIG_DISPLAY_DEMO
    if (strcmp(svc->spec.exec_path, "/dispsrv") == 0 ||
        strcmp(svc->spec.exec_path, "dispsrv") == 0)
        keep_display = MUPIX_DISPLAY_FD;
#endif

    if (pipe2(fail_pipe, 0) < 0)
        return -SVC_ERR_EXEC;
    mark_cloexec(fail_pipe[1]);

    const int pid = fork();
    if (pid == 0)
    {
        char *args[SVC_ARGV_CAP];

        if (con_in >= 0 && con_out >= 0 && keep_display < 0)
        {
            dup2(con_in, 0);
            dup2(con_out, 1);
            dup2(con_out, 2);
        }
        close_fds_except(fail_pipe[1], keep_display, -1, -1, -1);

        args[0] = (char *)svc->spec.name;
        exec_service(svc, exec_path, args, 1);
        write(fail_pipe[1], "X", 1);
        exit(127);
    }

    close(fail_pipe[1]);
    if (pid < 0)
    {
        close(fail_pipe[0]);
        return -SVC_ERR_EXEC;
    }

    const int exec_err = exec_failed(fail_pipe[0]);
    close(fail_pipe[0]);

    if (exec_err)
    {
        int st = 0;
        waitpid(pid, &st, 0);
        return -SVC_ERR_EXEC;
    }

    if (keep_display >= 0)
    {
        g_session_console[svc->id].fixed = 1;
        g_session_console[svc->id].source = -1;
        g_session_console[svc->id].generation = 0;
    }
    else
    {
        g_session_console[svc->id].fixed = 0;
        g_session_console[svc->id].source = source;
        g_session_console[svc->id].generation =
            source >= 0 ? g_mgr.services[source].generation : 0;
    }
    svc->pid = pid;
    return 0;
}

/* Session descriptors cannot be rewired in place. Refresh only sessions
 * that outlived their terminal. Keep the direct fallback when it is down. */
static void refresh_sessions(void)
{
    for (uint32_t i = 0; i < g_mgr.count; i++)
    {
        const svc_entry_t *svc = &g_mgr.services[i];
        uint32_t current = 0;

        if (!svc->spec.is_session || svc->state != SVC_STATE_READY ||
            g_session_console[i].fixed)
            continue;

        if (g_session_console[i].source >= 0)
        {
            const svc_entry_t *term = &g_mgr.services[g_session_console[i].source];
            if (term->state == SVC_STATE_READY)
                current = term->generation;
        }
        else
        {
            const int cidx = svcmgr_find(&g_mgr, "console");
            if (cidx >= 0 && g_mgr.services[cidx].state == SVC_STATE_READY)
                current = g_mgr.services[cidx].generation;
        }

        if (g_session_console[i].generation != current)
            svcmgr_cmd_restart(&g_mgr, svc->spec.name, monotonic_ms());
    }
}

static int ops_spawn(void *ctx, svc_entry_t *svc, uint64_t now_ms)
{
    char path_buf[SVC_PATH_MAX];
    struct mupix_stat st;
    int rc;

    (void)ctx;
    (void)now_ms;

    const char *exec_path = resolve_exec_path(svc->spec.exec_path, path_buf);
    if (!exec_path || stat(exec_path, &st) < 0)
        return -SVC_ERR_EXEC;

    /* Every service is born from its own token, never init's credential. */
    g_spawn_token_fd = service_token_open(svc->spec.name);
    if (g_spawn_token_fd < 0)
        return -SVC_ERR_EXEC;

    if (svc->spec.publish_name[0] &&
        strcmp(svc->spec.publish_name, LOG_SERVICE_NAME) == 0)
        rc = spawn_log_service(svc, exec_path);
    else
    {
        switch (svc->spec.proto)
        {
        case SVC_PROTO_CONSOLE:
            rc = spawn_console_service(svc, exec_path);
            break;
        case SVC_PROTO_PIPE_READY:
            rc = spawn_pipe_service(svc, exec_path);
            break;
        case SVC_PROTO_IPC_V2:
            rc = spawn_ipc2_service(svc, exec_path);
            break;
        case SVC_PROTO_SESSION:
            rc = spawn_session_service(svc, exec_path);
            break;
        default:
            rc = -SVC_ERR_EXEC;
            break;
        }
    }

    close(g_spawn_token_fd);
    g_spawn_token_fd = -1;
    return rc;
}

static const svcmgr_ops_t g_init_ops = {
    .spawn       = ops_spawn,
    .poll_ready  = ops_poll_ready,
    .publish     = ops_publish,
    .unpublish   = ops_unpublish,
    .signal      = ops_signal,
    .cleanup_fds = ops_cleanup_fds,
    .log         = init_log,
    .audit       = init_audit,
};

/* ------------------------------------------------------------------ */
/* Default init dynamic driver-instance supervisor table (0.7-D)      */
/*                                                                    */
/* A record lives from a successful spawn until drvmgr consumes its   */
/* exit status with SVC_OP_DRV_STATUS (which clears in_use).  Exited   */
/* records are kept, and listed by SVC_OP_LIST_DRVS, so a restarting   */
/* drvmgr never loses an exit status it has not polled yet.            */
/* ------------------------------------------------------------------ */

static int drv_proc_on_exit(int pid, int exit_status)
{
    for (int i = 0; i < INIT_MAX_DRV_PROCS; i++)
    {
        if (g_drv_procs[i].in_use && g_drv_procs[i].pid == pid)
        {
            g_drv_procs[i].exited = 1;
            g_drv_procs[i].exit_status = exit_status;
            if (g_drv_procs[i].stop_fd >= 0)
            {
                close(g_drv_procs[i].stop_fd);
                g_drv_procs[i].stop_fd = -1;
            }
            return 1;
        }
    }
    return 0;
}

static int spawn_driver_proc(const char *exec_name, int claim_fd,
                             uint32_t dev_id, uint32_t dev_gen,
                             uint32_t owner_gen, int *out_pid)
{
    char path_buf[SVC_PATH_MAX];
    struct mupix_stat st;
    int slot_idx = -1;
    int fail_pipe[2] = { -1, -1 };
    int stop_pipe[2] = { -1, -1 };
    int drv_cap = -1;

    if (!exec_name || !exec_name[0] || claim_fd < 0 || dev_id == 0 ||
        dev_gen == 0 || owner_gen == 0 || !out_pid)
        return -EINVAL;

    const char *exec_path = resolve_exec_path(exec_name, path_buf);
    if (!exec_path || stat(exec_path, &st) < 0)
        return -ENOENT;

    /*
     * A slot stays in_use after its driver exits until drvmgr consumes the
     * exit record with SVC_OP_DRV_STATUS.  Never overwrite an unconsumed
     * record: a full table is visible backpressure (-EAGAIN), not silent
     * data loss.
     */
    for (int i = 0; i < INIT_MAX_DRV_PROCS; i++)
    {
        if (!g_drv_procs[i].in_use)
        {
            slot_idx = i;
            break;
        }
    }
    if (slot_idx < 0)
        return -EAGAIN;

    /*
     * Restrict the claim capability handed to the driver instance to READ|WRITE
     * (dropping TRANSFER) so a driver cannot re-delegate exclusive device
     * ownership behind drvmgr's back.
     */
    drv_cap = cap_restrict(claim_fd, ACCESS_READ | ACCESS_WRITE);
    if (drv_cap < 0)
        return -EACCES;

    /* Driver instances run under their own token too (no init authority). */
    g_spawn_token_fd = service_token_open("driver");
    if (g_spawn_token_fd < 0)
    {
        close(drv_cap);
        return -EAGAIN;
    }

    if (pipe2(fail_pipe, 0) < 0)
    {
        close(g_spawn_token_fd);
        g_spawn_token_fd = -1;
        close(drv_cap);
        return -ENOMEM;
    }
    if (pipe2(stop_pipe, 0) < 0)
    {
        close(g_spawn_token_fd);
        g_spawn_token_fd = -1;
        close(fail_pipe[0]);
        close(fail_pipe[1]);
        close(drv_cap);
        return -ENOMEM;
    }
    mark_cloexec(fail_pipe[1]);
    mark_cloexec(stop_pipe[1]);
    {
        int fl = fcntl(stop_pipe[0], F_GETFL, 0);
        if (fl >= 0)
            fcntl(stop_pipe[0], F_SETFL, fl | O_NONBLOCK);
    }

    const int pid = fork();
    if (pid == 0)
    {
        char cap_arg[16], id_arg[16], gen_arg[16], own_arg[16], stop_arg[16];
        char *args[7];

        close_fds_except(drv_cap, fail_pipe[1], stop_pipe[0], -1, -1);
        itoa(drv_cap, cap_arg);
        itoa((int)dev_id, id_arg);
        itoa((int)dev_gen, gen_arg);
        itoa((int)owner_gen, own_arg);
        itoa(stop_pipe[0], stop_arg);
        args[0] = (char *)exec_name;
        args[1] = cap_arg;
        args[2] = id_arg;
        args[3] = gen_arg;
        args[4] = own_arg;
        args[5] = stop_arg;
        args[6] = 0;
        apply_spawn_token();
        execve(exec_path, args, 0);
        write(fail_pipe[1], "X", 1);
        exit(127);
    }

    close(fail_pipe[1]);
    close(stop_pipe[0]);
    close(drv_cap);
    close(g_spawn_token_fd);
    g_spawn_token_fd = -1;

    if (pid < 0)
    {
        close(fail_pipe[0]);
        close(stop_pipe[1]);
        return -EAGAIN;
    }

    const int exec_err = exec_failed(fail_pipe[0]);
    close(fail_pipe[0]);

    if (exec_err)
    {
        int status = 0;
        waitpid(pid, &status, 0);
        close(stop_pipe[1]);
        return -ENOENT;
    }

    g_drv_procs[slot_idx].in_use = 1;
    g_drv_procs[slot_idx].exited = 0;
    g_drv_procs[slot_idx].pid = pid;
    g_drv_procs[slot_idx].exit_status = 0;
    g_drv_procs[slot_idx].stop_fd = stop_pipe[1];
    g_drv_procs[slot_idx].dev_id = dev_id;
    g_drv_procs[slot_idx].dev_gen = dev_gen;
    g_drv_procs[slot_idx].owner_gen = owner_gen;
    {
        size_t n = 0;
        while (exec_name[n] && n + 1 < SVC_DRV_EXEC_MAX)
        {
            g_drv_procs[slot_idx].exec_path[n] = exec_name[n];
            n++;
        }
        g_drv_procs[slot_idx].exec_path[n] = '\0';
    }
    *out_pid = pid;
    return 0;
}

/* ------------------------------------------------------------------ */
/* IPC v2 control endpoint (/services/svc) handler                     */
/* ------------------------------------------------------------------ */

/* Profile names stay reserved even while the service restarts. */
static int reserved_name(const char *name)
{
    if (!strcmp(name, SVC_SERVICE_NAME))
        return 1;
    for (uint32_t i = 0; i < g_mgr.count; i++)
        if (!strcmp(name, g_mgr.services[i].spec.publish_name))
            return 1;
    return 0;
}

static void handle_registry(const mupix_ipc_msg_t *req)
{
    mupix_ipc_msg_t rep;
    ipc_msg_init(&rep, REGISTRY_PROTO);
    const uint32_t pid = ipc_peer_pid(req);
    const uint32_t op = (uint8_t)req->words[0];
    const uint32_t rights = (uint8_t)(req->words[0] >> 8);
    const uint32_t version = (uint16_t)(req->words[0] >> 16);
    uint32_t gen = (uint32_t)(req->words[0] >> 32);
    char name[REGISTRY_NAME_BYTES + 1] = {0};
    memcpy(name, &req->words[1], REGISTRY_NAME_BYTES);
    int rc = -EINVAL;
    int keep_fd = 0;
    /*
     * Authorization is by ownership, never by uid: a caller may publish,
     * open and remove names, but removal only succeeds for the process that
     * published the entry (registry_remove checks @pid) and profile names
     * stay reserved.  A peer credential with CAP_SERVICE_CONTROL will
     * narrow this further when services get their own policy (A9/A10).
     */
    if (!pid)
        rc = -EACCES;
    else if (!registry_name_valid(name))
        rc = -EINVAL;
    else if (op == REGISTRY_OPEN && req->cap_fd < 0 && !gen)
    {
        rc = registry_lookup(&g_registry, name, rights, version, &gen);
        if (rc >= 0)
        {
            rep.cap_fd = rc;
            rep.cap_rights = rights;
            rc = 0;
        }
    }
    else if (op == REGISTRY_PUBLISH && !gen && !rights && req->cap_fd >= 0)
    {
        if (reserved_name(name))
            rc = -EEXIST;
        else if (req->cap_rights != (ACCESS_IPC_CALL | ACCESS_TRANSFER))
            rc = -EACCES;
        else
        {
            rc = registry_publish(&g_registry, name, req->cap_fd, ACCESS_IPC_CALL,
                                  version, pid, 1, &gen);
            keep_fd = rc == 0;
        }
    }
    else if (op == REGISTRY_REMOVE && req->cap_fd < 0 && !rights && !version)
        rc = registry_remove(&g_registry, name, pid, gen);

    if (!keep_fd && req->cap_fd >= 0)
        close(req->cap_fd);
    rep.words[0] = (uint64_t)(int64_t)rc;
    rep.words[1] = gen;
    if (ipc_reply_v2(&rep) < 0 && keep_fd)
        registry_remove(&g_registry, name, pid, gen);
}

/* drvmgr reads the live driver list during startup to adopt existing
 * instances. Only its current READY generation may manage their lifetime. */
static int driver_control_allowed(const svcmgr_t *mgr, uint32_t op, int caller)
{
    if (op != SVC_OP_SPAWN_DRV && op != SVC_OP_STOP_DRV &&
        op != SVC_OP_DRV_STATUS && op != SVC_OP_LIST_DRVS)
        return 1;
    for (uint32_t i = 0; i < mgr->count; i++)
    {
        const svc_entry_t *svc = &mgr->services[i];
        if (svc->pid == caller && strcmp(svc->spec.publish_name, DRV_SERVICE_NAME) == 0)
            return svc->state == SVC_STATE_READY ||
                   (op == SVC_OP_LIST_DRVS && svc->state == SVC_STATE_STARTING);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Shutdown coordinator hooks (plan 0.10-03 §3.8)                      */
/* ------------------------------------------------------------------ */

static void init_sleep_ms(uint32_t ms)
{
    struct timespec ts;

    ts.tv_sec = (long)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    (void)nanosleep(&ts, NULL);
}

/* One non-blocking reap, exactly like the main loop's step 1. */
static int init_reap_one(void *ctx)
{
    int st = 0;

    (void)ctx;
    const int rpid = waitpid(-1, &st, WNOHANG);
    if (rpid <= 0)
        return 0;
    if (!drv_proc_on_exit(rpid, st))
        svcmgr_on_child_exit(&g_mgr, rpid, st, monotonic_ms());
    return 1;
}

/*
 * Stop every supervised driver instance before the drvmgr unbind: the
 * unbind path calls back into init (SVC_OP_STOP_DRV) and init is the
 * process blocked waiting for drvmgr's reply, so a live driver would
 * deadlock both sides.  The stop channel gets a graceful request first,
 * SIGTERM and finally SIGKILL.
 */
static void init_force_stop_drivers(void *ctx)
{
    (void)ctx;
    for (int i = 0; i < INIT_MAX_DRV_PROCS; i++)
    {
        init_drv_proc_t *p = &g_drv_procs[i];

        if (!p->in_use || p->exited)
            continue;
        if (p->stop_fd >= 0)
        {
            const char sig = 'S';
            (void)write(p->stop_fd, &sig, 1);
            close(p->stop_fd);
            p->stop_fd = -1;
        }
        if (p->pid > 0)
            (void)kill(p->pid, SIGTERM);
    }

    const uint64_t deadline = monotonic_ms() + 2000;
    for (;;)
    {
        int pending = 0;

        (void)init_reap_one(0);
        for (int i = 0; i < INIT_MAX_DRV_PROCS; i++)
            if (g_drv_procs[i].in_use && !g_drv_procs[i].exited)
                pending = 1;
        if (!pending || monotonic_ms() >= deadline)
            break;
        init_sleep_ms(10);
    }

    for (int i = 0; i < INIT_MAX_DRV_PROCS; i++)
    {
        init_drv_proc_t *p = &g_drv_procs[i];

        if (p->in_use && !p->exited && p->pid > 0)
            (void)kill(p->pid, SIGKILL);
    }
}

/* logd fsyncs and closes its storage file before the filesystem sync. */
static int init_log_detach(void *ctx)
{
    (void)ctx;
    const int lidx = svcmgr_find(&g_mgr, "logd");

    if (g_log_storage_pid <= 0 || lidx < 0 ||
        g_mgr.services[lidx].client_ep_fd < 0)
        return 0;

    log_client_t client;
    int rc = 0;

    if (log_client_init_ep(&client, g_mgr.services[lidx].client_ep_fd) == 0)
    {
        if (log_detach_storage(&client) < 0)
            rc = -EIO;
        log_client_destroy(&client);
    }
    else
    {
        rc = -EIO;
    }
    g_log_storage_pid = -1;
    return rc;
}

static void init_shutdown_log(void *ctx, uint32_t phase, uint16_t event_id,
                              int32_t status, const char *detail)
{
    (void)ctx;
    printf("[init] shutdown %s: %s (status %d)\n",
           svc_power_phase_str(phase), detail ? detail : "", (int)status);
    init_audit(0, "shutdown", 0, event_id, status,
               detail ? detail : svc_power_phase_str(phase));
}

static const shutdown_hooks_t g_shutdown_hooks = {
    .reap = init_reap_one,
    .force_stop_drivers = init_force_stop_drivers,
    .log_detach = init_log_detach,
    .log = init_shutdown_log,
    .ctx = 0,
};

/*
 * Op -> capability table (plan 0.10-03 §3.9).  A zero entry is a
 * read-only or self-scoped operation that the endpoint DAC alone
 * protects; READY is a service's own handshake, not a control request.
 */
static cap_t svc_op_capability(uint32_t op)
{
    switch (op)
    {
    case SVC_OP_START:
    case SVC_OP_STOP:
    case SVC_OP_RESTART:
        return CAP_SERVICE_CONTROL;
    case SVC_OP_SPAWN_DRV:
    case SVC_OP_STOP_DRV:
    case SVC_OP_DRV_STATUS:
        return CAP_DRIVER_CONTROL;
    case SVC_OP_POWER:
        return CAP_SYSTEM_SHUTDOWN;
    default:
        return 0;
    }
}

/*
 * SVC_OP_POWER policy fallback (B18): CAP_SYSTEM_SHUTDOWN authorizes the
 * caller; without it, the interim pre-Auth-B policy accepts the boot
 * identity only.  Auth-B (task 05) replaces this with the session owner of
 * the controlling terminal.  It grants nothing beyond a power request.
 */
static int power_policy_allows(const cred_info_t *peer)
{
    return peer && peer->uid == (uid_t)MUPIX_UID_BOOT;
}

static int svc_cmd_errno(int rc)
{
    if (rc == 0)
        return 0;
    if (rc == -1)
        return -ENOENT;
    if (rc == -3)
        return -EBUSY; /* shutdown frozen */
    return -EINVAL;
}

static void handle_ctl_msg(svcmgr_t *mgr, const mupix_ipc_msg_t *req,
                           uint64_t now_ms)
{
    mupix_ipc_msg_t rep;
    ipc_msg_init(&rep, SVC_IPC_PROTO);

    const uint32_t caller = ipc_peer_pid(req);
    const uint32_t op = (uint32_t)(req->words[0] & 0xFFFFu);
    cred_info_t peer_info;
    cred_t peer;

    /*
     * Capability policy (Auth-A A10): the peer credential attached to the
     * message decides, never a uid.  Service lifecycle needs
     * CAP_SERVICE_CONTROL, driver lifecycle CAP_DRIVER_CONTROL; the role
     * check below stays as an additional restriction.
     */
    memset(&peer_info, 0, sizeof(peer_info));
    memset(&peer, 0, sizeof(peer));
    if (ipc_peer_cred(req, &peer_info) == 0)
        cred_info_to_cred(&peer_info, &peer);

    const cap_t need = svc_op_capability(op);
    int authorized = 1;

    if (need != 0 && !cred_has_cap(&peer, need))
        authorized = (op == SVC_OP_POWER) && power_policy_allows(&peer_info);

    if (req->proto != SVC_IPC_PROTO || !caller || !authorized ||
        !driver_control_allowed(mgr, op, (int)caller))
    {
        const int32_t err = req->proto != SVC_IPC_PROTO ? -EINVAL
                            : !authorized                 ? -EPERM
                                                          : -EACCES;
        if (!authorized)
            init_audit(0, "svc", 0,
                       op == SVC_OP_POWER ? LOG_EVENT_SHUTDOWN_DENIED
                                          : LOG_EVENT_AUTH_DENIED,
                       -EPERM, svc_op_name(op));
        rep.words[0] = (uint64_t)(int64_t)err;
        if (req->cap_fd >= 0)
            close(req->cap_fd);
        ipc_reply_v2(&rep);
        return;
    }

    char name[SVC_NAME_MAX];

    switch (op)
    {
    case SVC_OP_READY:
    {
        const uint32_t svc_id = (uint32_t)(req->words[0] >> 32);
        const uint32_t gen = (uint32_t)req->words[1];
        const uint32_t ver = (uint32_t)req->words[2];
        const int rc = svc_id < mgr->count && mgr->services[svc_id].pid == (int)caller
                         ? svcmgr_handle_ready(mgr, svc_id, gen, ver, now_ms) : -1;
        rep.words[0] = (uint64_t)(int64_t)(rc == 0 ? 0 : -EINVAL);
        break;
    }

    case SVC_OP_LIST:
    {
        uint32_t max = (uint32_t)(req->words[0] >> 32);
        if (max == 0 || max > SVC_LIST_MAX)
            max = SVC_LIST_MAX;

        if (req->cap_fd < 0 || !g_list_window)
        {
            rep.words[0] = (uint64_t)(int64_t)(-EINVAL);
            break;
        }
        const int sz = shm_size(req->cap_fd);
        if (sz < 0 || (uint32_t)sz < sizeof(mupix_svc_info_t) ||
            (uint32_t)sz > SVC_LIST_BUF_SZ)
        {
            rep.words[0] = (uint64_t)(int64_t)(-EINVAL);
            break;
        }
        const uint32_t cap_entries = (uint32_t)sz / (uint32_t)sizeof(mupix_svc_info_t);
        if (max > cap_entries)
            max = cap_entries;

        if (shm_map(req->cap_fd, g_list_window, SHM_WRITABLE) < 0)
        {
            rep.words[0] = (uint64_t)(int64_t)(-EACCES);
            break;
        }
        const uint32_t count =
            svcmgr_snapshot(mgr, (mupix_svc_info_t *)g_list_window, max);
        shm_unmap(g_list_window);
        rep.words[0] = 0;
        rep.words[1] = (uint64_t)count;
        break;
    }

    case SVC_OP_STATUS:
    {
        svc_ipc_unpack_name(req->words, name);
        const int idx = svcmgr_find(mgr, name);
        if (idx < 0)
        {
            rep.words[0] = (uint64_t)(int64_t)(-ENOENT);
            break;
        }
        const svc_entry_t *e = &mgr->services[idx];
        rep.words[0] = 0;
        rep.words[1] = (uint64_t)(uint32_t)e->state |
                       ((uint64_t)(uint32_t)e->pid << 32);
        rep.words[2] = (uint64_t)e->generation;
        rep.words[3] = (uint64_t)e->restarts |
                       ((uint64_t)(uint32_t)e->last_error << 32);
        break;
    }

    case SVC_OP_START:
    {
        svc_ipc_unpack_name(req->words, name);
        const int rc = svcmgr_cmd_start(mgr, name, now_ms);
        rep.words[0] = (uint64_t)(int64_t)svc_cmd_errno(rc);
        break;
    }

    case SVC_OP_STOP:
    {
        svc_ipc_unpack_name(req->words, name);
        const int rc = svcmgr_cmd_stop(mgr, name, now_ms);
        rep.words[0] = (uint64_t)(int64_t)svc_cmd_errno(rc);
        break;
    }

    case SVC_OP_RESTART:
    {
        svc_ipc_unpack_name(req->words, name);
        const int rc = svcmgr_cmd_restart(mgr, name, now_ms);
        rep.words[0] = (uint64_t)(int64_t)svc_cmd_errno(rc);
        break;
    }

    case SVC_OP_PING:
    {
        uint32_t ready = 0;
        for (uint32_t i = 0; i < mgr->count; i++)
            if (mgr->services[i].state == SVC_STATE_READY)
                ready++;
        rep.words[0] = 0;
        rep.words[1] = (uint64_t)(uint32_t)getpid();
        rep.words[2] = (uint64_t)mgr->count;
        rep.words[3] = (uint64_t)ready;
        break;
    }

    case SVC_OP_SPAWN_DRV:
    {
        const uint32_t dev_id = svc_spawn_drv_dev_id(req->words[0]);
        const uint32_t dev_gen = svc_spawn_drv_dev_gen(req->words[0]);
        uint32_t owner_gen = 0;
        char drv_exec[SVC_DRV_EXEC_MAX];
        int child_pid = -1;

        svc_ipc_unpack_drv_exec(req->words, &owner_gen, drv_exec);
        const int rc = spawn_driver_proc(drv_exec, req->cap_fd, dev_id, dev_gen,
                                         owner_gen, &child_pid);
        if (rc < 0)
        {
            rep.words[0] = (uint64_t)(int64_t)rc;
        }
        else
        {
            rep.words[0] = 0;
            rep.words[1] = (uint64_t)(uint32_t)child_pid;
        }
        break;
    }

    case SVC_OP_STOP_DRV:
    {
        const int target_pid = (int)(uint32_t)(req->words[0] >> 32);
        const int force = req->words[1] != 0;
        int found = 0;

        for (int i = 0; i < INIT_MAX_DRV_PROCS; i++)
        {
            if (g_drv_procs[i].in_use && g_drv_procs[i].pid == target_pid)
            {
                found = 1;
                if (!g_drv_procs[i].exited)
                {
                    if (force)
                    {
                        if (g_drv_procs[i].stop_fd >= 0)
                        {
                            close(g_drv_procs[i].stop_fd);
                            g_drv_procs[i].stop_fd = -1;
                        }
                        kill(target_pid, 9);
                    }
                    else if (g_drv_procs[i].stop_fd >= 0)
                    {
                        /*
                         * Graceful stop: notify the driver through its stop
                         * pipe so it can reset hardware, quiesce DMA, and
                         * release handles cleanly.  drvmgr escalates to
                         * force=1 (SIGKILL) if the driver fails to exit in time.
                         */
                        const char sig = 'S';
                        (void)write(g_drv_procs[i].stop_fd, &sig, 1);
                        close(g_drv_procs[i].stop_fd);
                        g_drv_procs[i].stop_fd = -1;
                    }
                    else
                    {
                        kill(target_pid, 15);
                    }
                }
                break;
            }
        }
        rep.words[0] = (uint64_t)(int64_t)(found ? 0 : -ESRCH);
        break;
    }

    case SVC_OP_DRV_STATUS:
    {
        const int target_pid = (int)(uint32_t)(req->words[0] >> 32);
        rep.words[0] = 0;
        rep.words[1] = SVC_DRV_STATE_UNKNOWN;
        for (int i = 0; i < INIT_MAX_DRV_PROCS; i++)
        {
            if (g_drv_procs[i].in_use && g_drv_procs[i].pid == target_pid)
            {
                if (g_drv_procs[i].exited)
                {
                    rep.words[1] = SVC_DRV_STATE_EXITED;
                    rep.words[2] = (uint64_t)(int64_t)g_drv_procs[i].exit_status;
                    /* Consume the record so the slot can be reused. */
                    g_drv_procs[i].in_use = 0;
                }
                else
                {
                    rep.words[1] = SVC_DRV_STATE_RUNNING;
                }
                break;
            }
        }
        break;
    }

    case SVC_OP_LIST_DRVS:
    {
        uint32_t max = (uint32_t)(req->words[0] >> 32);
        if (max == 0 || max > SVC_DRV_LIST_MAX)
            max = SVC_DRV_LIST_MAX;

        if (req->cap_fd < 0 || !g_list_window)
        {
            rep.words[0] = (uint64_t)(int64_t)(-EINVAL);
            break;
        }
        const int sz = shm_size(req->cap_fd);
        if (sz < 0 || (uint32_t)sz < sizeof(mupix_svc_drv_info_t) ||
            (uint32_t)sz > SVC_LIST_BUF_SZ)
        {
            rep.words[0] = (uint64_t)(int64_t)(-EINVAL);
            break;
        }
        const uint32_t cap_entries =
            (uint32_t)sz / (uint32_t)sizeof(mupix_svc_drv_info_t);
        if (max > cap_entries)
            max = cap_entries;

        if (shm_map(req->cap_fd, g_list_window, SHM_WRITABLE) < 0)
        {
            rep.words[0] = (uint64_t)(int64_t)(-EACCES);
            break;
        }

        mupix_svc_drv_info_t *dst = (mupix_svc_drv_info_t *)g_list_window;
        uint32_t count = 0;
        for (int i = 0; i < INIT_MAX_DRV_PROCS && count < max; i++)
        {
            const init_drv_proc_t *p = &g_drv_procs[i];
            if (!p->in_use)
                continue;
            memset(&dst[count], 0, sizeof(dst[count]));
            dst[count].pid = p->pid;
            /* Exited records stay listed until DRV_STATUS consumes them. */
            dst[count].state = p->exited ? SVC_DRV_STATE_EXITED
                                        : SVC_DRV_STATE_RUNNING;
            dst[count].dev_id = p->dev_id;
            dst[count].dev_gen = p->dev_gen;
            dst[count].owner_gen = p->owner_gen;
            dst[count].exit_status = p->exit_status;
            memcpy(dst[count].exec_path, p->exec_path, SVC_DRV_EXEC_MAX);
            count++;
        }
        shm_unmap(g_list_window);
        rep.words[0] = 0;
        rep.words[1] = (uint64_t)count;
        break;
    }

    case SVC_OP_POWER:
    {
        const uint32_t mode = svc_power_mode(req->words[0]);
        const uint32_t pflags = (uint32_t)req->words[1];
        shutdown_result_t res;

        if (g_shutdown_done)
        {
            rep.words[0] = (uint64_t)(int64_t)(-EBUSY);
            break;
        }
        const int rc = init_shutdown_run(mgr, &g_shutdown_hooks, mode, pflags,
                                         caller, &res);
        rep.words[0] = (uint64_t)(int64_t)res.status;
        rep.words[1] = (uint64_t)res.last_phase;
        rep.words[2] = svc_power_pack_counts(res.stopped_services,
                                            res.unbound_drivers);
        rep.words[3] = svc_power_pack_counts(res.synced_volumes,
                                            res.quarantine_devices);
        if (rc == 0 && mode == SVC_POWER_QUIESCE)
            g_shutdown_done = 1;
        break;
    }

    default:
        rep.words[0] = (uint64_t)(int64_t)(-ENOSYS);
        break;
    }

    if (req->cap_fd >= 0)
        close(req->cap_fd);
    ipc_reply_v2(&rep);
}

/* ------------------------------------------------------------------ */
/* Profile loading (initrd /services.conf with built-in fallback)      */
/* ------------------------------------------------------------------ */

static const char g_builtin_default_profile[] =
    "[service]\n"
    "name=logd\nexec=/logd\npublish=log\nproto=ipc2\nversion=1\n"
    "restart=on-failure\nmax_restarts=3\nwindow_ms=10000\nbackoff_ms=200\n"
    "ready_timeout_ms=5000\noptional=1\n"
    "[service]\n"
    "name=console\nexec=/consrv\npublish=console\nproto=console\n"
    "restart=on-failure\nmax_restarts=3\nwindow_ms=10000\nbackoff_ms=200\noptional=1\n"
    "[service]\n"
    "name=block\nexec=/blksrv\npublish=block\nproto=pipe\n"
    "restart=on-failure\nmax_restarts=3\nwindow_ms=10000\nbackoff_ms=200\noptional=1\n"
    "[service]\n"
    "name=fs\nexec=/fssrv\nargs=--mount /disk --device auto --uid logd\npublish=fs\nproto=pipe\nrequires=block\n"
    "restart=on-failure\nmax_restarts=3\nwindow_ms=10000\nbackoff_ms=200\noptional=1\n"
    "[service]\n"
    "name=net\nexec=/netsrv\npublish=net\nproto=pipe\n"
    "restart=never\noptional=1\n"
    "[service]\n"
    "name=proc\nexec=/procsrv\npublish=proc\nproto=pipe\n"
    "restart=on-failure\nmax_restarts=3\nwindow_ms=10000\nbackoff_ms=200\noptional=1\n"
    "[service]\n"
    "name=drvmgr\nexec=/drvmgr\npublish=drvmgr\nproto=ipc2\nversion=1\n"
    "restart=on-failure\nmax_restarts=3\nwindow_ms=10000\nbackoff_ms=200\nready_timeout_ms=5000\noptional=1\n"
    "[service]\n"
    "name=display\nexec=/dispsrv\nproto=console\n"
    "restart=on-failure\nmax_restarts=3\nwindow_ms=10000\nbackoff_ms=200\noptional=1\n"
    "[service]\n"
    "name=shell\nexec=/shell\nproto=session\n"
    "restart=always\nmax_restarts=8\nwindow_ms=10000\nbackoff_ms=0\nsession=1\n";

/*
 * Boot service order (plan 0.10-03 B10, §3.7): logd is the first userspace
 * service and no service may depend on it.
 *
 * The profile is declarative, so a wrong order would otherwise be honoured.
 * The move happens before validation and before anything is spawned: ids are
 * renumbered, dependency names are resolved later, and the per-session
 * console table is indexed by id only when a service starts.
 *
 * A requires=logd edge is removed with a diagnostic instead of being kept:
 * logd is optional by design, its crash must never cascade to other
 * services, and a hidden dependency would turn a logd restart into a
 * full boot-service restart.
 */
static void enforce_log_service_order(void)
{
    const int idx = svcmgr_find(&g_mgr, "logd");

    if (idx > 0)
    {
        svc_entry_t first = g_mgr.services[idx];

        for (int i = idx; i > 0; i--)
            g_mgr.services[i] = g_mgr.services[i - 1];
        g_mgr.services[0] = first;
        for (uint32_t i = 0; i < g_mgr.count; i++)
            g_mgr.services[i].id = i;
        init_log(0, "boot order: logd promoted to the first service");
    }

    for (uint32_t i = 0; i < g_mgr.count; i++)
    {
        svc_entry_t *e = &g_mgr.services[i];
        uint32_t keep = 0;

        for (uint32_t d = 0; d < e->spec.dep_count; d++)
        {
            if (strcmp(e->spec.deps[d], "logd") == 0)
            {
                init_log(0, "boot order: dropping requires=logd from a service");
                continue;
            }
            if (keep != d)
                strcpy(e->spec.deps[keep], e->spec.deps[d]);
            keep++;
        }
        e->spec.dep_count = keep;
    }
    g_mgr.validated = 0;
}

static void load_boot_profile(svcmgr_t *mgr)
{
    static char buf[PROFILE_MAX_BYTES + 1];
    int fd = open("/services.conf", O_RDONLY);

    if (fd >= 0)
    {
        int total = 0;
        while (total < (int)sizeof(buf))
        {
            const int n = read(fd, buf + total, (int)sizeof(buf) - total);
            if (n <= 0)
            {
                if (n < 0)
                    total = -1;
                break;
            }
            total += n;
        }
        close(fd);

        if (total > 0 && total <= PROFILE_MAX_BYTES &&
            svcmgr_parse_profile(mgr, buf, (size_t)total) > 0)
        {
            init_log(0, "loaded profile /services.conf");
            return;
        }
        init_log(0, "invalid /services.conf, falling back to built-in profile");
        svcmgr_init(mgr, &g_init_ops, 0);
    }

    svcmgr_parse_profile(mgr, g_builtin_default_profile,
                         strlen(g_builtin_default_profile));
}

/*
 * Hand the log storage directory to logd once the writable filesystem is
 * ready, and again after every logd restart (the new instance has no
 * storage until it is told).  The directory is "/var/log" on the mounted
 * volume; with the read-only initrd at "/" that is /disk/var/log, the
 * logical /var/log of plan 00 L8.  Failures are silent: logd keeps serving
 * from its ring and LOG_STATS reports degraded.
 */
static void log_storage_step(void)
{
    const int lidx = svcmgr_find(&g_mgr, "logd");
    const int fidx = svcmgr_find(&g_mgr, "fs");
    char path[SVC_PATH_MAX];
    int dir;

    if (lidx < 0 || fidx < 0)
        return;

    svc_entry_t *log_svc = &g_mgr.services[lidx];
    if (log_svc->state != SVC_STATE_READY || log_svc->pid <= 0 ||
        log_svc->client_ep_fd < 0)
        return;
    if (g_log_storage_pid == log_svc->pid)
        return;

    const uint64_t now = monotonic_ms();
    if (now < g_log_storage_retry_ms)
        return;
    g_log_storage_retry_ms = now + 1000;

    if (!fs_is_mounted() || fs_is_readonly())
        return;

    const char *mount = fs_mount_path();
    if (!mount || !mount[0])
        return;

    /*
     * The directory lives on the userspace volume: "/var/log" relative to
     * its root, i.e. <mount>/var/log in the global namespace.  The raw fs_*
     * calls take volume-relative paths; the POSIX open below needs the
     * routing bridge, which init keeps off for its own files.
     */
    (void)fs_mkdir("/var");
    (void)fs_mkdir("/var/log");

    size_t at = 0;
    while (mount[at] && at + 1 < sizeof(path))
    {
        path[at] = mount[at];
        at++;
    }
    const char *tail = "/var/log";
    while (*tail && at + 1 < sizeof(path))
        path[at++] = *tail++;
    path[at] = '\0';

    fs_libc_bypass(0);
    dir = open(path, O_RDONLY);
    if (dir >= 0)
    {
        /*
         * Narrow the directory to the log service when the volume can
         * store metadata.  FAT32 synthesizes ownership from its mount
         * record instead (fssrv --uid logd), so a failure here is not an
         * error: the mount already makes /var/log writable by logd.
         */
        const service_policy_t *log_policy = service_policy_for("logd");
        if (log_policy &&
            fchown(dir, (int)log_policy->uid, (int)log_policy->gid) == 0)
            (void)fchmod(dir, 0750);
    }
    fs_libc_bypass(1);
    if (dir < 0)
        return;

    log_client_t client;
    if (log_client_init_ep(&client, log_svc->client_ep_fd) == 0)
    {
        if (log_attach_storage(&client, dir) == 0)
            g_log_storage_pid = log_svc->pid;
        log_client_destroy(&client);
    }
    close(dir);
}

/* ------------------------------------------------------------------ */
/* Root selection from PID 1's boot arguments (plan 0.10-03 B6)       */
/* ------------------------------------------------------------------ */

static rootmount_t g_rootmount;
static int g_root_step_done;
static uint64_t g_root_next_attempt_ms;

static void root_diag(void *ctx, const char *what, const char *value,
                      const char *code)
{
    (void)ctx;
    printf("init: %s=%s: %s\n", what ? what : "root", value ? value : "",
           code ? code : "?");
}

static void root_note(void *ctx, const char *msg)
{
    (void)ctx;
    printf("init: %s\n", msg ? msg : "");
}

/*
 * Drive root/usr selection from the main loop.  It needs the block and fs
 * services READY; attempts are spaced 100 ms and bounded by rootdelay.
 */
static void root_step(void)
{
    rm_actions_t act;
    rm_runtime_t rt;
    const uint64_t now = monotonic_ms();
    int bidx;
    int fidx;

    if (g_root_step_done || now < g_root_next_attempt_ms)
        return;
    g_root_next_attempt_ms = now + 100;

    memset(&rt, 0, sizeof(rt));
    rt.block_ep = -1;
    rt.fs_ep = -1;
    rt.block_name = "block";
    rt.now_ms = now;

    bidx = svcmgr_find(&g_mgr, "block");
    fidx = svcmgr_find(&g_mgr, "fs");
    if (bidx >= 0 && g_mgr.services[bidx].state == SVC_STATE_READY &&
        g_mgr.services[bidx].client_ep_fd >= 0)
        rt.block_ep = g_mgr.services[bidx].client_ep_fd;
    if (fidx >= 0 && g_mgr.services[fidx].state == SVC_STATE_READY &&
        g_mgr.services[fidx].client_ep_fd >= 0)
        rt.fs_ep = g_mgr.services[fidx].client_ep_fd;

    memset(&act, 0, sizeof(act));
    act.diag = root_diag;
    act.note = root_note;

    if (rootmount_step(&g_rootmount, &rt, &act))
        g_root_step_done = 1;
}

/*
 * When a disk root or /usr is requested, the filesystem server must start
 * without a default mount: init selects the volume (and its per-mount
 * policy) itself through FS_OP_OPEN_VOLUME.  Otherwise the profile's
 * normal /disk mount stays.
 */
static void apply_root_profile(void)
{
    int idx;

    if (g_root_step_done || !rootmount_uses_volumes(&g_rootmount))
        return;
    idx = svcmgr_find(&g_mgr, "fs");
    if (idx < 0)
        return;
    strcpy(g_mgr.services[idx].spec.args,
           "--mount /disk --device auto --no-mount --uid logd");
    init_log(0, "root selection requested; fs starts without a default mount");
}

int main(int argc, char *argv[])
{
    fs_libc_bypass(1);

    /* Boot arguments: PID 1 is the only consumer (plan 0.10-03 B3/B6). */
    rootmount_parse(&g_rootmount, argc, argv);
    rootmount_defaults(&g_rootmount);
    if (g_rootmount.root_flags.bad)
    {
        root_diag(NULL, "rootflags", g_rootmount.root_flags.text, RM_E_BADFLAGS);
        g_root_step_done = 1;
    }
    else if (g_rootmount.usr_flags.bad)
    {
        root_diag(NULL, "usrflags", g_rootmount.usr_flags.text, RM_E_BADFLAGS);
        g_root_step_done = 1;
    }

    init_log(0, "MUPIX service manager starting");

    /*
     * Auth-A A10: load the declarative service/device policy and hand each
     * spawned service its own ONE_SHOT token.  Init keeps the K7 policy set
     * for itself, but its INHERITABLE set is empty: nothing exec'd from init
     * inherits its authority by accident (spawns apply a token explicitly).
     */
    load_policies();
    (void)cap_set_inheritable(0);

    for (int i = 0; i < INIT_MAX_DRV_PROCS; i++)
        g_drv_procs[i].stop_fd = -1;

    reserve_list_window();

    /* The bootstrap descriptor number is chosen by fd allocation, not ABI. */
    g_ctl_ep = endpoint_create();
    uint32_t registration;
    if (g_ctl_ep < 0 ||
        (g_registry_client = cap_restrict(g_ctl_ep, ACCESS_IPC_CALL)) < 0 ||
        registry_publish(&g_registry, SVC_SERVICE_NAME, g_ctl_ep,
                         ACCESS_IPC_CALL, 1, getpid(), 0, &registration) < 0)
    {
        init_log(0, "cannot create control endpoint");
        return 1;
    }
    mark_cloexec(g_ctl_ep);

    svcmgr_init(&g_mgr, &g_init_ops, 0);
    load_boot_profile(&g_mgr);
    enforce_log_service_order();
    apply_root_profile();

    struct mupix_display_info dinfo;
    const int have_display = display_info(MUPIX_DISPLAY_FD, &dinfo) == 0;
    const int didx = svcmgr_find(&g_mgr, "display");

#if CONFIG_DISPLAY_DEMO
    /*
     * Demo session: dispsrv runs as the session itself (it keeps the
     * display fd), so the display terminal service must not also start.
     * The demo reads the hardware input queue directly, so the console
     * service is not started either: exactly one consumer stays.
     */
    if (have_display)
    {
        const int sidx = svcmgr_find(&g_mgr, "shell");
        if (sidx >= 0)
        {
            strcpy(g_mgr.services[sidx].spec.exec_path, "/dispsrv");
            g_mgr.services[sidx].spec.restart = SVC_RESTART_NEVER;
        }
    }
    if (didx >= 0)
        svcmgr_remove(&g_mgr, "display");
    if (have_display)
        svcmgr_remove(&g_mgr, "console");
#else
    /*
     * The display terminal, when present, is the session console.  Without
     * a display its service cannot start and is dropped; consrv always
     * owns the hardware input queue and forwards to the display terminal
     * over the pipe below.
     */
    if (didx >= 0)
    {
        char path_buf[SVC_PATH_MAX];
        struct mupix_stat st;
        const char *path =
            resolve_exec_path(g_mgr.services[didx].spec.exec_path, path_buf);

        if (!have_display || !path || stat(path, &st) < 0)
            svcmgr_remove(&g_mgr, "display");
    }
#endif

    /*
     * Wire consrv -> display terminal input forwarding before any service
     * starts.  init keeps both ends for their lifetime: every consrv
     * generation inherits the write end and every dispsrv generation the
     * read end.
     */
    if (svcmgr_find(&g_mgr, "display") >= 0)
    {
        if (pipe2(g_input_fwd, 0) == 0)
        {
            mark_cloexec(g_input_fwd[0]);
            mark_cloexec(g_input_fwd[1]);
        }
        else
        {
            g_input_fwd[0] = -1;
            g_input_fwd[1] = -1;
            init_log(0, "cannot create the display input pipe");
        }
    }

    svcmgr_validate(&g_mgr);
    svcmgr_step(&g_mgr, monotonic_ms());

    for (;;)
    {
        /* 1. Reap all exited children and reparented orphans non-blocking. */
        for (;;)
        {
            int st = 0;
            const int rpid = waitpid(-1, &st, WNOHANG);
            if (rpid <= 0)
                break;
            if (!drv_proc_on_exit(rpid, st))
                svcmgr_on_child_exit(&g_mgr, rpid, st, monotonic_ms());
        }

        registry_sweep(&g_registry);

        /* 2. Advance lifecycles, readiness polls, timeouts, and backoffs. */
        svcmgr_step(&g_mgr, monotonic_ms());

        refresh_sessions();
        log_storage_step();
        root_step();

        /* 3. Use one event loop for the two distinct IPC protocols. */
        mupix_ipc_msg_t req;
        ipc_msg_init(&req, 0);
        req.flags = IPC_FLAG_PEER;
        req.deadline_ns = 20ULL * 1000000ULL;
        if (ipc_recv_v2(g_ctl_ep, &req) == 0)
        {
            if (req.proto == REGISTRY_PROTO)
                handle_registry(&req);
            else
                handle_ctl_msg(&g_mgr, &req, monotonic_ms());
        }
    }

    /* main() never returns: PID 1 must stay alive to supervise services. */
    printf("[init] main loop exited unexpectedly\n");
    exit(1);
}
