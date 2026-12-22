// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include "svcmgr.h"

#include <errno.h>
#include <log.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Small freestanding-safe string helpers (no stdio/snprintf needed)   */
/* ------------------------------------------------------------------ */

static void copy_str(char *dst, size_t cap, const char *src)
{
    size_t i = 0;

    if (!dst || cap == 0)
        return;
    if (src)
    {
        while (i + 1 < cap && src[i] != '\0')
        {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

static void append_str(char *dst, size_t cap, const char *src)
{
    size_t len = 0;

    if (!dst || !src || cap == 0)
        return;
    while (len < cap - 1 && dst[len] != '\0')
        len++;
    while (len < cap - 1 && *src != '\0')
        dst[len++] = *src++;
    dst[len] = '\0';
}

static void append_u32(char *dst, size_t cap, uint32_t val)
{
    char tmp[16];
    int n = 0;

    if (val == 0)
    {
        append_str(dst, cap, "0");
        return;
    }
    while (val > 0 && n < 15)
    {
        tmp[n++] = (char)('0' + (val % 10u));
        val /= 10u;
    }
    char rev[16];
    for (int i = 0; i < n; i++)
        rev[i] = tmp[n - 1 - i];
    rev[n] = '\0';
    append_str(dst, cap, rev);
}

static void mgr_log(const svcmgr_t *mgr, const char *msg)
{
    if (mgr && mgr->ops && mgr->ops->log && msg)
        mgr->ops->log(mgr->ops_ctx, msg);
}

static void mgr_log_svc(const svcmgr_t *mgr, const svc_entry_t *svc,
                        const char *detail)
{
    char buf[160];

    buf[0] = '\0';
    append_str(buf, sizeof(buf), "svcmgr: ");
    append_str(buf, sizeof(buf), svc ? svc->spec.name : "?");
    if (svc && svc->generation > 0)
    {
        append_str(buf, sizeof(buf), " (gen ");
        append_u32(buf, sizeof(buf), svc->generation);
        append_str(buf, sizeof(buf), ")");
    }
    append_str(buf, sizeof(buf), ": ");
    append_str(buf, sizeof(buf), detail);
    mgr_log(mgr, buf);
}

static void mgr_audit(const svcmgr_t *mgr, const svc_entry_t *svc,
                      uint16_t event_id, int32_t error, const char *detail)
{
    if (mgr && mgr->ops && mgr->ops->audit)
        mgr->ops->audit(mgr->ops_ctx, svc ? svc->spec.name : "?",
                        svc ? svc->generation : 0, event_id, error, detail);
}

static int parse_u32(const char *s, uint32_t *out)
{
    uint32_t v = 0;

    if (!s || !*s)
        return -1;
    for (; *s; s++)
    {
        if (*s < '0' || *s > '9')
            return -1;
        const uint32_t d = (uint32_t)(*s - '0');
        if (v > (0xFFFFFFFFu - d) / 10u)
            return -1;
        v = v * 10u + d;
    }
    *out = v;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Initialization & registration                                       */
/* ------------------------------------------------------------------ */

void svcmgr_init(svcmgr_t *mgr, const svcmgr_ops_t *ops, void *ops_ctx)
{
    if (!mgr)
        return;
    memset(mgr, 0, sizeof(*mgr));
    mgr->ops = ops;
    mgr->ops_ctx = ops_ctx;
    for (uint32_t i = 0; i < SVC_MAX_SERVICES; i++)
    {
        mgr->services[i].pid = -1;
        mgr->services[i].client_ep_fd = -1;
        mgr->services[i].aux_ep_fd = -1;
        mgr->services[i].ready_pipe_fd = -1;
        for (uint32_t d = 0; d < SVC_MAX_DEPS; d++)
            mgr->services[i].dep_idx[d] = -1;
    }
}

void svcmgr_spec_defaults(svc_spec_t *spec)
{
    if (!spec)
        return;
    memset(spec, 0, sizeof(*spec));
    spec->proto = SVC_PROTO_PIPE_READY;
    spec->proto_version = 1;
    spec->restart = SVC_RESTART_ON_FAILURE;
    spec->max_restarts = SVC_DEFAULT_MAX_RESTARTS;
    spec->window_ms = SVC_DEFAULT_WINDOW_MS;
    spec->backoff_ms = SVC_DEFAULT_BACKOFF_MS;
    spec->ready_timeout_ms = SVC_DEFAULT_READY_TIMEOUT_MS;
    spec->stop_timeout_ms = SVC_DEFAULT_STOP_TIMEOUT_MS;
    spec->optional = 0;
    spec->is_session = 0;
}

int svcmgr_find(const svcmgr_t *mgr, const char *name)
{
    if (!mgr || !name || !*name)
        return -1;
    for (uint32_t i = 0; i < mgr->count; i++)
    {
        if (strcmp(mgr->services[i].spec.name, name) == 0)
            return (int)i;
    }
    return -1;
}

int svcmgr_add(svcmgr_t *mgr, const svc_spec_t *spec)
{
    if (!mgr || !spec || !spec->name[0] || !spec->exec_path[0])
        return -1;
    if (mgr->count >= SVC_MAX_SERVICES)
        return -1;
    if (svcmgr_find(mgr, spec->name) >= 0)
        return -1;
    if (spec->dep_count > SVC_MAX_DEPS)
        return -1;

    const uint32_t id = mgr->count++;
    svc_entry_t *e = &mgr->services[id];

    memset(e, 0, sizeof(*e));
    e->id = id;
    e->spec = *spec;
    e->spec.name[SVC_NAME_MAX - 1] = '\0';
    e->spec.exec_path[SVC_PATH_MAX - 1] = '\0';
    e->spec.publish_name[SVC_PUB_MAX - 1] = '\0';
    e->spec.args[SVC_ARGS_MAX - 1] = '\0';
    if (e->spec.max_restarts > SVC_MAX_RESTART_HISTORY)
        e->spec.max_restarts = SVC_MAX_RESTART_HISTORY;
    if (e->spec.ready_timeout_ms == 0)
        e->spec.ready_timeout_ms = SVC_DEFAULT_READY_TIMEOUT_MS;
    if (e->spec.stop_timeout_ms == 0)
        e->spec.stop_timeout_ms = SVC_DEFAULT_STOP_TIMEOUT_MS;

    e->state = SVC_STATE_WAITING;
    e->last_error = SVC_ERR_NONE;
    e->pid = -1;
    e->client_ep_fd = -1;
    e->aux_ep_fd = -1;
    e->ready_pipe_fd = -1;
    for (uint32_t d = 0; d < SVC_MAX_DEPS; d++)
        e->dep_idx[d] = -1;

    mgr->validated = 0;
    return (int)id;
}

/* ------------------------------------------------------------------ */
/* Declarative profile parser ([service] sections, key=value lines)    */
/* ------------------------------------------------------------------ */

static int is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r';
}

static void trim_line(char *s)
{
    size_t start = 0;
    size_t len = strlen(s);

    while (start < len && is_space(s[start]))
        start++;
    if (start > 0)
    {
        for (size_t i = 0; i <= len - start; i++)
            s[i] = s[start + i];
    }
    len = strlen(s);
    while (len > 0 && is_space(s[len - 1]))
        s[--len] = '\0';
}

static int apply_kv(svc_spec_t *spec, const char *key, const char *val)
{
    uint32_t num;

    if (strcmp(key, "name") == 0)
    {
        if (strlen(val) >= sizeof(spec->name))
            return -1;
        copy_str(spec->name, sizeof(spec->name), val);
    }
    else if (strcmp(key, "exec") == 0)
    {
        if (strlen(val) + (val[0] != '/') >= sizeof(spec->exec_path))
            return -1;
        copy_str(spec->exec_path, sizeof(spec->exec_path), val);
    }
    else if (strcmp(key, "publish") == 0)
    {
        if (strlen(val) >= sizeof(spec->publish_name))
            return -1;
        for (size_t i = 0; val[i]; i++)
            if (val[i] == '/')
                return -1;
        copy_str(spec->publish_name, sizeof(spec->publish_name), val);
    }
    else if (strcmp(key, "args") == 0)
    {
        if (strlen(val) >= sizeof(spec->args))
            return -1;
        copy_str(spec->args, sizeof(spec->args), val);
    }
    else if (strcmp(key, "requires") == 0)
    {
        /* Comma-separated dependency names. */
        const char *p = val;
        while (*p)
        {
            while (*p == ',' || is_space(*p))
                p++;
            if (!*p)
                break;
            if (spec->dep_count >= SVC_MAX_DEPS)
                return -1;
            char dep[SVC_NAME_MAX];
            size_t k = 0;
            while (*p && *p != ',' && !is_space(*p))
            {
                if (k + 1 >= sizeof(dep))
                    return -1;
                dep[k++] = *p;
                p++;
            }
            dep[k] = '\0';
            if (k > 0)
                copy_str(spec->deps[spec->dep_count++], SVC_NAME_MAX, dep);
        }
    }
    else if (strcmp(key, "proto") == 0)
    {
        if (strcmp(val, "pipe") == 0)
            spec->proto = SVC_PROTO_PIPE_READY;
        else if (strcmp(val, "console") == 0)
            spec->proto = SVC_PROTO_CONSOLE;
        else if (strcmp(val, "ipc2") == 0)
            spec->proto = SVC_PROTO_IPC_V2;
        else if (strcmp(val, "session") == 0)
        {
            spec->proto = SVC_PROTO_SESSION;
            spec->is_session = 1;
        }
        else
            return -1;
    }
    else if (strcmp(key, "version") == 0)
    {
        if (parse_u32(val, &num) < 0 || !num || num > 65535)
            return -1;
        spec->proto_version = num;
    }
    else if (strcmp(key, "restart") == 0)
    {
        if (strcmp(val, "never") == 0)
            spec->restart = SVC_RESTART_NEVER;
        else if (strcmp(val, "on-failure") == 0)
            spec->restart = SVC_RESTART_ON_FAILURE;
        else if (strcmp(val, "always") == 0)
            spec->restart = SVC_RESTART_ALWAYS;
        else
            return -1;
    }
    else if (strcmp(key, "max_restarts") == 0)
    {
        if (parse_u32(val, &num) < 0)
            return -1;
        spec->max_restarts = num;
    }
    else if (strcmp(key, "window_ms") == 0)
    {
        if (parse_u32(val, &num) < 0)
            return -1;
        spec->window_ms = num;
    }
    else if (strcmp(key, "backoff_ms") == 0)
    {
        if (parse_u32(val, &num) < 0)
            return -1;
        spec->backoff_ms = num;
    }
    else if (strcmp(key, "ready_timeout_ms") == 0)
    {
        if (parse_u32(val, &num) < 0)
            return -1;
        spec->ready_timeout_ms = num;
    }
    else if (strcmp(key, "stop_timeout_ms") == 0)
    {
        if (parse_u32(val, &num) < 0)
            return -1;
        spec->stop_timeout_ms = num;
    }
    else if (strcmp(key, "optional") == 0)
    {
        if (parse_u32(val, &num) < 0 || num > 1)
            return -1;
        spec->optional = (uint8_t)num;
    }
    else if (strcmp(key, "session") == 0)
    {
        if (parse_u32(val, &num) < 0 || num > 1)
            return -1;
        spec->is_session = (uint8_t)num;
        if (num)
            spec->proto = SVC_PROTO_SESSION;
    }
    else
    {
        return -1;
    }
    return 0;
}

int svcmgr_parse_profile(svcmgr_t *mgr, const char *text, size_t len)
{
    svc_spec_t cur;
    int in_section = 0;
    int added = 0;
    size_t pos = 0;

    if (!mgr || !text)
        return -1;

    while (pos <= len)
    {
        char line[160];
        size_t k = 0;

        int comment = 0;
        while (pos < len && text[pos] != '\n')
        {
            const char c = text[pos++];
            if (c == '\0')
                return -1;
            if (c == '#')
                comment = 1;
            if (comment)
                continue;
            if (k + 1 >= sizeof(line))
                return -1;
            line[k++] = c;
        }
        line[k] = '\0';
        pos++;

        trim_line(line);
        if (line[0] == '\0')
            continue;

        if (strcmp(line, "[service]") == 0)
        {
            if (in_section)
            {
                if (svcmgr_add(mgr, &cur) < 0)
                    return -1;
                added++;
            }
            svcmgr_spec_defaults(&cur);
            in_section = 1;
            continue;
        }

        if (!in_section)
            return -1;

        char *eq = NULL;
        for (size_t i = 0; line[i]; i++)
        {
            if (line[i] == '=')
            {
                eq = &line[i];
                break;
            }
        }
        if (!eq)
            return -1;

        *eq = '\0';
        char *key = line;
        char *val = eq + 1;
        trim_line(key);
        trim_line(val);
        if (apply_kv(&cur, key, val) < 0)
            return -1;
    }

    if (in_section)
    {
        if (svcmgr_add(mgr, &cur) < 0)
            return -1;
        added++;
    }

    return added;
}

/* ------------------------------------------------------------------ */
/* Dependency graph validation (missing deps + cycle detection)        */
/* ------------------------------------------------------------------ */

static void mark_invalid(svcmgr_t *mgr, svc_entry_t *svc, svc_error_t err,
                         const char *detail)
{
    if (svc->state == SVC_STATE_INVALID)
        return;
    svc->state = SVC_STATE_INVALID;
    svc->last_error = err;
    mgr_log_svc(mgr, svc, detail);
}

/* 3-color DFS: 0 = unvisited, 1 = visiting (on stack), 2 = clean */
static int dfs_detect_cycle(svcmgr_t *mgr, uint32_t u, uint8_t color[],
                            int32_t stack[], uint32_t depth)
{
    svc_entry_t *e = &mgr->services[u];

    if (e->state == SVC_STATE_INVALID)
        return 0;

    color[u] = 1;
    stack[depth] = (int32_t)u;

    for (uint32_t d = 0; d < e->spec.dep_count; d++)
    {
        const int32_t v = e->dep_idx[d];
        if (v < 0)
            continue;
        if (color[v] == 1)
        {
            /* Found a cycle: mark every node in the cycle chain and log it. */
            char msg[192];
            msg[0] = '\0';
            append_str(msg, sizeof(msg), "dependency cycle: ");
            uint32_t start = 0;
            while (start <= depth && stack[start] != v)
                start++;
            for (uint32_t k = start; k <= depth; k++)
            {
                svc_entry_t *ce = &mgr->services[stack[k]];
                if (k > start)
                    append_str(msg, sizeof(msg), " -> ");
                append_str(msg, sizeof(msg), ce->spec.name);
            }
            append_str(msg, sizeof(msg), " -> ");
            append_str(msg, sizeof(msg), mgr->services[v].spec.name);
            mgr_log(mgr, msg);

            for (uint32_t k = start; k <= depth; k++)
            {
                svc_entry_t *ce = &mgr->services[stack[k]];
                ce->state = SVC_STATE_INVALID;
                ce->last_error = SVC_ERR_CYCLE;
            }
            return 1;
        }
        if (color[v] == 0)
        {
            if (dfs_detect_cycle(mgr, (uint32_t)v, color, stack, depth + 1))
            {
                color[u] = 2;
                return 1;
            }
        }
    }

    color[u] = 2;
    return 0;
}

int svcmgr_validate(svcmgr_t *mgr)
{
    if (!mgr)
        return 0;

    /* Pass 1: resolve every declared dependency name. */
    for (uint32_t i = 0; i < mgr->count; i++)
    {
        svc_entry_t *e = &mgr->services[i];
        unsigned argc = e->spec.proto == SVC_PROTO_IPC_V2 ? 5u :
                        e->spec.proto == SVC_PROTO_SESSION ? 1u : 3u;
        for (const char *p = e->spec.args; *p; p++)
            if (*p != ' ' && *p != '\t' &&
                (p == e->spec.args || p[-1] == ' ' || p[-1] == '\t'))
                argc++;
        if (argc >= SVC_ARGV_CAP)
            mark_invalid(mgr, e, SVC_ERR_INVALID_PROFILE, "too many arguments");

        const char *pub = e->spec.publish_name;
        if (*pub)
        {
            if (e->spec.is_session || strcmp(pub, SVC_SERVICE_NAME) == 0)
                mark_invalid(mgr, e, SVC_ERR_INVALID_PROFILE, "invalid publication");
            for (uint32_t j = 0; j < i; j++)
            {
                svc_entry_t *other = &mgr->services[j];
                if (strcmp(pub, other->spec.publish_name) == 0)
                {
                    mark_invalid(mgr, other, SVC_ERR_INVALID_PROFILE, "duplicate publication");
                    mark_invalid(mgr, e, SVC_ERR_INVALID_PROFILE, "duplicate publication");
                }
            }
        }
        if (e->spec.is_session != (e->spec.proto == SVC_PROTO_SESSION))
            mark_invalid(mgr, e, SVC_ERR_INVALID_PROFILE, "conflicting session protocol");

        for (uint32_t d = 0; d < e->spec.dep_count; d++)
        {
            const int idx = svcmgr_find(mgr, e->spec.deps[d]);
            e->dep_idx[d] = (int32_t)idx;
            if (idx < 0)
            {
                char msg[128];
                msg[0] = '\0';
                append_str(msg, sizeof(msg), "missing mandatory dependency '");
                append_str(msg, sizeof(msg), e->spec.deps[d]);
                append_str(msg, sizeof(msg), "'");
                mark_invalid(mgr, e, SVC_ERR_MISSING_DEP, msg);
            }
            else if (idx == (int)i)
            {
                mark_invalid(mgr, e, SVC_ERR_CYCLE, "self-dependency cycle");
            }
        }
    }

    /* Pass 2: cycle detection (repeat until no remaining cycles). */
    for (uint32_t pass = 0; pass < mgr->count; pass++)
    {
        uint8_t color[SVC_MAX_SERVICES];
        int32_t stack[SVC_MAX_SERVICES];
        int found = 0;

        memset(color, 0, sizeof(color));
        for (uint32_t i = 0; i < mgr->count; i++)
        {
            if (mgr->services[i].state == SVC_STATE_INVALID || color[i] != 0)
                continue;
            if (dfs_detect_cycle(mgr, i, color, stack, 0))
            {
                found = 1;
                break;
            }
        }
        if (!found)
            break;
    }

    /* Pass 3: propagate INVALID transitively to dependents of invalid nodes. */
    int changed = 1;
    while (changed)
    {
        changed = 0;
        for (uint32_t i = 0; i < mgr->count; i++)
        {
            svc_entry_t *e = &mgr->services[i];
            if (e->state == SVC_STATE_INVALID)
                continue;
            for (uint32_t d = 0; d < e->spec.dep_count; d++)
            {
                const int32_t dep = e->dep_idx[d];
                if (dep >= 0 &&
                    mgr->services[dep].state == SVC_STATE_INVALID)
                {
                    char msg[128];
                    msg[0] = '\0';
                    append_str(msg, sizeof(msg), "blocked by invalid dependency '");
                    append_str(msg, sizeof(msg), mgr->services[dep].spec.name);
                    append_str(msg, sizeof(msg), "'");
                    mark_invalid(mgr, e, SVC_ERR_MISSING_DEP, msg);
                    changed = 1;
                    break;
                }
            }
        }
    }

    int invalid_count = 0;
    for (uint32_t i = 0; i < mgr->count; i++)
    {
        if (mgr->services[i].state == SVC_STATE_INVALID)
            invalid_count++;
    }

    mgr->validated = 1;
    return invalid_count;
}

/* ------------------------------------------------------------------ */
/* Lifecycle helpers                                                   */
/* ------------------------------------------------------------------ */

static int svc_is_active_process(const svc_entry_t *e)
{
    return e->state == SVC_STATE_STARTING ||
           e->state == SVC_STATE_READY ||
           e->state == SVC_STATE_STOPPING;
}

static int svc_depends_on(const svc_entry_t *e, uint32_t target_id)
{
    for (uint32_t d = 0; d < e->spec.dep_count; d++)
    {
        if (e->dep_idx[d] == (int32_t)target_id)
            return 1;
    }
    return 0;
}

static int svc_has_active_dependents(const svcmgr_t *mgr, uint32_t id)
{
    for (uint32_t i = 0; i < mgr->count; i++)
    {
        if (i == id)
            continue;
        const svc_entry_t *other = &mgr->services[i];
        if (svc_depends_on(other, id) && svc_is_active_process(other))
            return 1;
    }
    return 0;
}

static int svc_deps_all_ready(const svcmgr_t *mgr, const svc_entry_t *e)
{
    for (uint32_t d = 0; d < e->spec.dep_count; d++)
    {
        const int32_t dep = e->dep_idx[d];
        if (dep < 0)
            return 0;
        if (mgr->services[dep].state != SVC_STATE_READY)
            return 0;
    }
    return 1;
}

static void svc_unpublish(svcmgr_t *mgr, svc_entry_t *e)
{
    if (e->published && mgr->ops && mgr->ops->unpublish)
        mgr->ops->unpublish(mgr->ops_ctx, e);
    e->published = 0;
}

static void svc_cleanup_fds(svcmgr_t *mgr, svc_entry_t *e)
{
    if (mgr->ops && mgr->ops->cleanup_fds)
        mgr->ops->cleanup_fds(mgr->ops_ctx, e);
    e->client_ep_fd = -1;
    e->aux_ep_fd = -1;
    e->ready_pipe_fd = -1;
}

static void svc_enter_ready(svcmgr_t *mgr, svc_entry_t *e, uint64_t now_ms)
{
    if (e->spec.publish_name[0] && mgr->ops && mgr->ops->publish)
    {
        if (mgr->ops->publish(mgr->ops_ctx, e) != 0)
        {
            mgr_log_svc(mgr, e, "publication failed");
            e->last_error = SVC_ERR_BAD_READY;
            e->state = SVC_STATE_STOPPING;
            e->stop_start_ms = now_ms;
            e->term_sent = e->kill_sent = 1;
            if (e->pid > 0 && mgr->ops->signal)
                mgr->ops->signal(mgr->ops_ctx, e->pid, 9);
            return;
        }
        e->published = 1;
    }
    e->state = SVC_STATE_READY;
    e->ready_ms = now_ms;
    e->ever_ready = 1;
    e->last_error = SVC_ERR_NONE;
    mgr_log_svc(mgr, e, "READY");
    mgr_audit(mgr, e, LOG_EVENT_SERVICE_START, 0, "ready");
}

static void svc_schedule_restart_or_fail(svcmgr_t *mgr, svc_entry_t *e,
                                         uint64_t now_ms, int exit_status)
{
    /* The shutdown coordinator owns the machine: never respawn. */
    if (mgr->frozen)
    {
        e->state = (exit_status == 0 && e->last_error == SVC_ERR_NONE)
                       ? SVC_STATE_STOPPED
                       : SVC_STATE_FAILED;
        return;
    }

    if (e->spec.restart == SVC_RESTART_NEVER ||
        (e->spec.restart == SVC_RESTART_ON_FAILURE && exit_status == 0 &&
         e->last_error == SVC_ERR_NONE))
    {
        e->state = (exit_status == 0 && e->last_error == SVC_ERR_NONE)
                       ? SVC_STATE_STOPPED
                       : SVC_STATE_FAILED;
        return;
    }

    /* A normal logout must not exhaust the crash budget and lock the
     * operator out of the console. Keep a delay even on repeated EOF. */
    if (e->spec.proto == SVC_PROTO_SESSION && exit_status == 0 &&
        e->last_error == SVC_ERR_NONE)
    {
        uint32_t delay = e->spec.backoff_ms;
        if (delay < 200)
            delay = 200;
        if (delay > SVC_MAX_BACKOFF_MS)
            delay = SVC_MAX_BACKOFF_MS;
        e->restarts++;
        e->backoff_until_ms = now_ms + delay;
        e->state = SVC_STATE_BACKOFF;
        mgr_audit(mgr, e, LOG_EVENT_SERVICE_RESTART, 0,
                  "session exited, restarting");
        return;
    }

    /* Prune restart timestamps outside the sliding observation window. */
    uint32_t keep = 0;
    for (uint32_t i = 0; i < e->restart_hist_count; i++)
    {
        if (e->spec.window_ms == 0 ||
            (now_ms >= e->restart_hist[i] &&
             now_ms - e->restart_hist[i] < e->spec.window_ms))
        {
            e->restart_hist[keep++] = e->restart_hist[i];
        }
    }
    e->restart_hist_count = keep;

    if (e->spec.max_restarts > 0 &&
        e->restart_hist_count >= e->spec.max_restarts)
    {
        e->last_error = SVC_ERR_BUDGET_EXHAUSTED;
        e->state = SVC_STATE_FAILED;
        mgr_log_svc(mgr, e, "restart budget exhausted, stopping");
        mgr_audit(mgr, e, LOG_EVENT_SERVICE_EXIT, -EAGAIN,
                  "restart budget exhausted");
        return;
    }

    if (e->restart_hist_count < SVC_MAX_RESTART_HISTORY)
        e->restart_hist[e->restart_hist_count++] = now_ms;
    e->restarts++;

    uint32_t shift = e->restart_hist_count > 1 ? e->restart_hist_count - 1 : 0;
    if (shift > 4)
        shift = 4;
    uint64_t delay = (uint64_t)e->spec.backoff_ms << shift;
    if (delay > SVC_MAX_BACKOFF_MS)
        delay = SVC_MAX_BACKOFF_MS;

    if (delay == 0)
    {
        e->state = SVC_STATE_WAITING;
    }
    else
    {
        e->backoff_until_ms = now_ms + delay;
        e->state = SVC_STATE_BACKOFF;
    }
    mgr_audit(mgr, e, LOG_EVENT_SERVICE_RESTART, 0, "restart scheduled");
}

/*
 * Initiate a graceful reverse-order stop of @id and all active dependents.
 * @dep_cascade: 1 if stopped because a dependency crashed or is restarting,
 * so the dependent automatically re-enters WAITING when its dependency recovers.
 */
static void svc_begin_stop_recursive(svcmgr_t *mgr, uint32_t id,
                                     uint8_t want_restart,
                                     uint8_t dep_cascade,
                                     uint64_t now_ms)
{
    svc_entry_t *e = &mgr->services[id];

    /* Cascade stop to active dependents first. */
    for (uint32_t i = 0; i < mgr->count; i++)
    {
        if (i == id)
            continue;
        svc_entry_t *dep = &mgr->services[i];
        if (!svc_depends_on(dep, id))
            continue;
        if (svc_is_active_process(dep) || dep->state == SVC_STATE_BACKOFF)
        {
            svc_begin_stop_recursive(mgr, i, 0,
                                     (uint8_t)(want_restart || dep_cascade),
                                     now_ms);
        }
    }

    if (dep_cascade)
        e->restart_on_dep = 1;
    if (want_restart)
        e->want_restart = 1;

    if (!svc_is_active_process(e))
    {
        svc_unpublish(mgr, e);
        svc_cleanup_fds(mgr, e);
        if (e->want_restart)
        {
            e->want_restart = 0;
            e->state = SVC_STATE_WAITING;
        }
        else if (e->restart_on_dep)
        {
            e->restart_on_dep = 0;
            e->state = SVC_STATE_WAITING;
        }
        else if (e->state != SVC_STATE_INVALID)
        {
            e->state = SVC_STATE_STOPPED;
        }
        return;
    }

    if (e->state != SVC_STATE_STOPPING)
    {
        svc_unpublish(mgr, e);
        e->state = SVC_STATE_STOPPING;
        e->stop_start_ms = now_ms;
        e->term_sent = 0;
        e->kill_sent = 0;
        mgr_log_svc(mgr, e, "STOPPING");
    }
}

static void svc_try_spawn(svcmgr_t *mgr, svc_entry_t *e, uint64_t now_ms)
{
    /* Snapshot dependency generations before spawning. */
    for (uint32_t d = 0; d < e->spec.dep_count; d++)
    {
        const int32_t dep = e->dep_idx[d];
        e->dep_gen[d] = (dep >= 0) ? mgr->services[dep].generation : 0;
    }

    e->generation++;
    e->pid = -1;
    e->last_error = SVC_ERR_NONE;
    e->start_ms = now_ms;
    e->term_sent = 0;
    e->kill_sent = 0;
    e->state = SVC_STATE_STARTING;

    int rc = -SVC_ERR_EXEC;
    if (mgr->ops && mgr->ops->spawn)
        rc = mgr->ops->spawn(mgr->ops_ctx, e, now_ms);

    if (rc < 0 || e->pid <= 0)
    {
        e->last_error = SVC_ERR_EXEC;
        e->pid = -1;
        svc_cleanup_fds(mgr, e);
        mgr_log_svc(mgr, e, "exec/spawn failed");
        if (e->spec.optional && !e->ever_ready)
        {
            e->state = SVC_STATE_STOPPED;
            return;
        }
        svc_schedule_restart_or_fail(mgr, e, now_ms, 127);
        return;
    }

    if (e->spec.proto == SVC_PROTO_CONSOLE ||
        e->spec.proto == SVC_PROTO_SESSION)
    {
        svc_enter_ready(mgr, e, now_ms);
    }
}

/* ------------------------------------------------------------------ */
/* Event loop step, readiness & child exit                             */
/* ------------------------------------------------------------------ */

/* The head service has settled once: no further boot ordering is needed. */
static int lead_has_settled(const svcmgr_t *mgr)
{
    if (mgr->count == 0)
        return 1;
    switch (mgr->services[0].state)
    {
    case SVC_STATE_READY:
    case SVC_STATE_STOPPED:
    case SVC_STATE_FAILED:
    case SVC_STATE_BACKOFF:
    case SVC_STATE_INVALID:
        return 1;
    default:
        return 0;
    }
}

void svcmgr_step(svcmgr_t *mgr, uint64_t now_ms)
{
    if (!mgr)
        return;
    if (!mgr->validated)
        svcmgr_validate(mgr);

    /* 1. Advance STOPPING services (reverse-order SIGTERM -> SIGKILL). */
    for (uint32_t i = 0; i < mgr->count; i++)
    {
        svc_entry_t *e = &mgr->services[i];
        if (e->state != SVC_STATE_STOPPING)
            continue;
        if (e->pid <= 0)
            continue;

        /* Wait for dependents to stop first before signaling this service. */
        if (svc_has_active_dependents(mgr, i))
            continue;

        if (!e->term_sent)
        {
            e->term_sent = 1;
            e->stop_start_ms = now_ms;
            if (mgr->ops && mgr->ops->signal)
                mgr->ops->signal(mgr->ops_ctx, e->pid, 15);
        }
        else if (!e->kill_sent &&
                 now_ms >= e->stop_start_ms &&
                 now_ms - e->stop_start_ms >= e->spec.stop_timeout_ms)
        {
            e->kill_sent = 1;
            mgr_log_svc(mgr, e, "stop grace expired, sending SIGKILL");
            if (mgr->ops && mgr->ops->signal)
                mgr->ops->signal(mgr->ops_ctx, e->pid, 9);
        }
    }

    /* 2. Advance STARTING services (pipe readiness & monotonic timeout). */
    for (uint32_t i = 0; i < mgr->count; i++)
    {
        svc_entry_t *e = &mgr->services[i];
        if (e->state != SVC_STATE_STARTING)
            continue;

        if (e->spec.proto == SVC_PROTO_PIPE_READY &&
            mgr->ops && mgr->ops->poll_ready)
        {
            const int pr = mgr->ops->poll_ready(mgr->ops_ctx, e);
            if (pr > 0)
            {
                svc_enter_ready(mgr, e, now_ms);
                continue;
            }
            if (pr < 0)
            {
                e->last_error = SVC_ERR_EARLY_EXIT;
                mgr_log_svc(mgr, e, "ready pipe closed before READY");
                e->state = SVC_STATE_STOPPING;
                e->stop_start_ms = now_ms;
                e->term_sent = 1;
                e->kill_sent = 1;
                if (e->pid > 0 && mgr->ops->signal)
                    mgr->ops->signal(mgr->ops_ctx, e->pid, 9);
                continue;
            }
        }

        if (now_ms >= e->start_ms &&
            now_ms - e->start_ms >= e->spec.ready_timeout_ms)
        {
            e->last_error = SVC_ERR_READY_TIMEOUT;
            mgr_log_svc(mgr, e, "readiness timeout, sending SIGKILL");
            e->state = SVC_STATE_STOPPING;
            e->stop_start_ms = now_ms;
            e->term_sent = 1;
            e->kill_sent = 1;
            if (e->pid > 0 && mgr->ops && mgr->ops->signal)
                mgr->ops->signal(mgr->ops_ctx, e->pid, 9);
        }
    }

    /* 3. Advance BACKOFF timers. */
    for (uint32_t i = 0; i < mgr->count; i++)
    {
        svc_entry_t *e = &mgr->services[i];
        if (e->state == SVC_STATE_BACKOFF && now_ms >= e->backoff_until_ms)
            e->state = SVC_STATE_WAITING;
    }

    /* 4. Start eligible non-session services whose dependencies are READY.
     * The lead service goes first: nothing else starts until it has settled
     * once (B10), unless its own ready timeout has already run out.
     * A frozen manager (shutdown in progress) starts nothing. */
    if (mgr->frozen)
        return;
    if (!mgr->lead_settled && lead_has_settled(mgr))
        mgr->lead_settled = 1;
    for (uint32_t i = 0; i < mgr->count; i++)
    {
        svc_entry_t *e = &mgr->services[i];
        if (e->spec.is_session || e->state != SVC_STATE_WAITING)
            continue;
        if (i > 0 && !mgr->lead_settled)
        {
            if (!mgr->lead_deadline_set)
            {
                mgr->lead_deadline_set = 1;
                mgr->lead_deadline_ms =
                    now_ms + mgr->services[0].spec.ready_timeout_ms + 1000u;
            }
            if (now_ms < mgr->lead_deadline_ms)
                continue;
            mgr->lead_settled = 1;
        }
        if (!svc_deps_all_ready(mgr, e))
            continue;
        svc_try_spawn(mgr, e, now_ms);
        if (i == 0 && !mgr->lead_settled && lead_has_settled(mgr))
            mgr->lead_settled = 1;
    }

    /* 5. Check whether boot services have settled so sessions may launch. */
    if (!mgr->boot_settled)
    {
        int pending = 0;
        for (uint32_t i = 0; i < mgr->count; i++)
        {
            const svc_entry_t *e = &mgr->services[i];
            if (e->spec.is_session)
                continue;
            if (e->state == SVC_STATE_STARTING)
            {
                pending = 1;
                break;
            }
            if (e->state == SVC_STATE_WAITING && svc_deps_all_ready(mgr, e))
            {
                pending = 1;
                break;
            }
        }
        if (!pending)
            mgr->boot_settled = 1;
    }

    /* 6. Start session services once boot services have settled. */
    if (mgr->boot_settled)
    {
        for (uint32_t i = 0; i < mgr->count; i++)
        {
            svc_entry_t *e = &mgr->services[i];
            if (!e->spec.is_session || e->state != SVC_STATE_WAITING)
                continue;
            if (!svc_deps_all_ready(mgr, e))
                continue;
            svc_try_spawn(mgr, e, now_ms);
        }
    }
}

int svcmgr_handle_ready(svcmgr_t *mgr, uint32_t svc_id, uint32_t generation,
                        uint32_t proto_version, uint64_t now_ms)
{
    if (!mgr || svc_id >= mgr->count)
        return -1;

    svc_entry_t *e = &mgr->services[svc_id];
    if (e->state != SVC_STATE_STARTING || e->spec.proto != SVC_PROTO_IPC_V2)
        return -1;

    /* Reject stale-generation or mismatched protocol readiness signals. */
    if (generation != e->generation || proto_version != e->spec.proto_version)
    {
        mgr_log_svc(mgr, e, "rejected stale/mismatched READY signal");
        return -1;
    }

    svc_enter_ready(mgr, e, now_ms);
    return e->state == SVC_STATE_READY ? 0 : -1;
}

void svcmgr_on_child_exit(svcmgr_t *mgr, int pid, int exit_status,
                          uint64_t now_ms)
{
    if (!mgr || pid <= 0)
        return;

    svc_entry_t *e = NULL;
    for (uint32_t i = 0; i < mgr->count; i++)
    {
        if (mgr->services[i].pid == pid)
        {
            e = &mgr->services[i];
            break;
        }
    }
    if (!e)
        return; /* reparented orphan process: cleanly reaped */

    const svc_state_t prev = e->state;
    const svc_error_t prev_err = e->last_error;

    e->pid = -1;
    e->term_sent = 0;
    e->kill_sent = 0;
    svc_unpublish(mgr, e);
    svc_cleanup_fds(mgr, e);

    if (prev == SVC_STATE_STOPPING)
    {
        if (e->want_restart)
        {
            e->want_restart = 0;
            e->restart_on_dep = 0;
            e->last_error = SVC_ERR_NONE;
            e->state = SVC_STATE_WAITING;
            return;
        }
        if (e->restart_on_dep)
        {
            e->restart_on_dep = 0;
            e->last_error = SVC_ERR_NONE;
            e->state = SVC_STATE_WAITING;
            return;
        }
        if (prev_err == SVC_ERR_READY_TIMEOUT || prev_err == SVC_ERR_EARLY_EXIT ||
            prev_err == SVC_ERR_BAD_READY)
        {
            if (e->spec.optional && !e->ever_ready)
            {
                e->state = SVC_STATE_STOPPED;
                return;
            }
            svc_schedule_restart_or_fail(mgr, e, now_ms,
                                         exit_status ? exit_status : 1);
            return;
        }
        e->state = SVC_STATE_STOPPED;
        mgr_log_svc(mgr, e, "STOPPED");
        return;
    }

    /* Unexpected exit from STARTING or READY. */
    if (prev == SVC_STATE_STARTING)
        e->last_error = SVC_ERR_EARLY_EXIT;
    else if (exit_status != 0)
        e->last_error = SVC_ERR_CRASH;
    else
        e->last_error = SVC_ERR_NONE;

    /*
     * Cascade stop to active dependents so they never keep talking to a dead
     * or restarted dependency generation; they re-enter WAITING once stopped.
     */
    for (uint32_t i = 0; i < mgr->count; i++)
    {
        if (i == e->id)
            continue;
        svc_entry_t *dep = &mgr->services[i];
        if (svc_depends_on(dep, e->id) && svc_is_active_process(dep))
            svc_begin_stop_recursive(mgr, i, 0, 1, now_ms);
    }

    if (e->spec.optional && prev == SVC_STATE_STARTING && !e->ever_ready)
    {
        e->state = SVC_STATE_STOPPED;
        mgr_log_svc(mgr, e, "optional service unavailable");
        return;
    }

    mgr_log_svc(mgr, e, "exited");
    mgr_audit(mgr, e, LOG_EVENT_SERVICE_CRASH, 0, "service exited");
    svc_schedule_restart_or_fail(mgr, e, now_ms, exit_status);
}

/* ------------------------------------------------------------------ */
/* Administrative commands                                             */
/* ------------------------------------------------------------------ */

/* Wake the complete chain before running the scheduler. A recursive step
 * could spawn a waiting child and then overwrite its live PID on return. */
static void prepare_start(svcmgr_t *mgr, svc_entry_t *e, uint8_t seen[], int requested)
{
    if (seen[e->id] || svc_is_active_process(e))
        return;
    seen[e->id] = 1;
    for (uint32_t d = 0; d < e->spec.dep_count; d++)
        prepare_start(mgr, &mgr->services[e->dep_idx[d]], seen, 0);

    if (requested || e->state == SVC_STATE_STOPPED || e->state == SVC_STATE_FAILED)
    {
        e->restart_hist_count = 0;
        e->last_error = SVC_ERR_NONE;
        e->want_restart = 0;
        e->restart_on_dep = 0;
        e->state = SVC_STATE_WAITING;
    }
}

int svcmgr_cmd_start(svcmgr_t *mgr, const char *name, uint64_t now_ms)
{
    const int idx = svcmgr_find(mgr, name);
    if (idx < 0)
        return -1;
    if (mgr->frozen)
        return -3;
    if (!mgr->validated)
        svcmgr_validate(mgr);
    svc_entry_t *e = &mgr->services[idx];
    if (e->state == SVC_STATE_INVALID)
        return -2;
    if (svc_is_active_process(e))
        return 0;

    uint8_t seen[SVC_MAX_SERVICES] = {0};
    prepare_start(mgr, e, seen, 1);
    svcmgr_step(mgr, now_ms);
    return 0;
}

int svcmgr_cmd_stop(svcmgr_t *mgr, const char *name, uint64_t now_ms)
{
    const int idx = svcmgr_find(mgr, name);
    if (idx < 0)
        return -1;

    svc_entry_t *e = &mgr->services[idx];
    if (e->state == SVC_STATE_INVALID)
        return -2;

    e->want_restart = 0;
    e->restart_on_dep = 0;
    svc_begin_stop_recursive(mgr, (uint32_t)idx, 0, 0, now_ms);
    svcmgr_step(mgr, now_ms);
    return 0;
}

int svcmgr_cmd_restart(svcmgr_t *mgr, const char *name, uint64_t now_ms)
{
    const int idx = svcmgr_find(mgr, name);
    if (idx < 0)
        return -1;
    if (mgr->frozen)
        return -3;

    svc_entry_t *e = &mgr->services[idx];
    if (e->state == SVC_STATE_INVALID)
        return -2;

    if (!svc_is_active_process(e))
        return svcmgr_cmd_start(mgr, name, now_ms);

    e->restart_hist_count = 0;
    e->last_error = SVC_ERR_NONE;
    svc_begin_stop_recursive(mgr, (uint32_t)idx, 1, 0, now_ms);
    svcmgr_step(mgr, now_ms);
    return 0;
}

void svcmgr_set_frozen(svcmgr_t *mgr, int frozen)
{
    if (mgr)
        mgr->frozen = frozen ? 1 : 0;
}

int svcmgr_is_frozen(const svcmgr_t *mgr)
{
    return mgr ? mgr->frozen : 0;
}

int svcmgr_remove(svcmgr_t *mgr, const char *name)
{
    if (!mgr || !name)
        return -1;

    const int idx = svcmgr_find(mgr, name);
    if (idx < 0)
        return -1;

    /* Pre-boot only: nothing has spawned, so shifting entries and
     * renumbering ids cannot strand a running child or a dependency. */
    for (uint32_t i = (uint32_t)idx; i + 1 < mgr->count; i++)
    {
        mgr->services[i] = mgr->services[i + 1];
        mgr->services[i].id = i;
    }
    mgr->count--;
    memset(&mgr->services[mgr->count], 0, sizeof(mgr->services[0]));
    mgr->validated = 0;
    return 0;
}

uint32_t svcmgr_snapshot(const svcmgr_t *mgr, mupix_svc_info_t *out,
                         uint32_t max)
{
    if (!mgr || !out || max == 0)
        return 0;

    const uint32_t n = mgr->count < max ? mgr->count : max;
    for (uint32_t i = 0; i < n; i++)
    {
        const svc_entry_t *e = &mgr->services[i];
        memset(&out[i], 0, sizeof(out[i]));
        copy_str(out[i].name, sizeof(out[i].name), e->spec.name);
        copy_str(out[i].publish, sizeof(out[i].publish), e->spec.publish_name);
        out[i].state = (uint32_t)e->state;
        out[i].pid = e->pid;
        out[i].generation = e->generation;
        out[i].restarts = e->restarts;
        out[i].last_error = (uint32_t)e->last_error;
        out[i].flags = (e->spec.optional ? SVC_INFO_FLAG_OPTIONAL : 0u) |
                       (e->spec.is_session ? SVC_INFO_FLAG_SESSION : 0u);
    }
    return n;
}
