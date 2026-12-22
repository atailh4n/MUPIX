// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/shell/jobs.c - the shell's job table (plan 00 H7).
 *
 * The table is a fixed array of slots; each job keeps a stable id, the
 * process group, the still-live member pids, its running/stopped state and
 * the command text shown by "jobs".  Everything here is plain
 * bookkeeping, which is what lets tests/test_shell_jobs.c exercise it on
 * the host: exec.c decodes wait(2) statuses into sh_job_event values and
 * does the fork/kill/tcsetpgrp work.
 */
#include "jobs.h"

static sh_job g_jobs[SH_JOB_MAX];
static int g_next_id;

/* ------------------------------------------------------------------ */
/* Small string helpers (the in-tree libc has no strncmp/strchr)       */
/* ------------------------------------------------------------------ */

static int job_strlen(const char *s)
{
    int n = 0;

    while (s && s[n])
        n++;
    return n;
}

static int job_strcmp(const char *a, const char *b)
{
    while (*a && *a == *b)
    {
        a++;
        b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

static int job_strncmp(const char *a, const char *b, int n)
{
    for (int i = 0; i < n; i++)
    {
        if (a[i] != b[i])
            return (unsigned char)a[i] - (unsigned char)b[i];
        if (!a[i])
            return 0;
    }
    return 0;
}

static int job_contains(const char *hay, const char *needle)
{
    const int nlen = job_strlen(needle);
    const int hlen = job_strlen(hay);

    if (nlen == 0)
        return 1;
    for (int i = 0; i + nlen <= hlen; i++)
        if (job_strncmp(hay + i, needle, nlen) == 0)
            return 1;
    return 0;
}

static void job_copy(char *dst, int cap, const char *src)
{
    int i = 0;

    if (cap <= 0)
        return;
    while (src && src[i] && i < cap - 1)
    {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

/* Parse a decimal number; -1 on overflow or no digits. */
static int job_parse_int(const char *s)
{
    int v = 0;

    if (!s || *s < '0' || *s > '9')
        return -1;
    while (*s >= '0' && *s <= '9')
    {
        if (v > 100000)
            return -1;
        v = v * 10 + (*s - '0');
        s++;
    }
    return v;
}

/* ------------------------------------------------------------------ */
/* Table                                                              */
/* ------------------------------------------------------------------ */

void sh_jobs_init(void)
{
    for (int i = 0; i < SH_JOB_MAX; i++)
    {
        g_jobs[i].used = 0;
        g_jobs[i].npids = 0;
        g_jobs[i].cmd[0] = '\0';
    }
    g_next_id = 1;
}

sh_job *sh_job_add(int pgid, const int *pids, int npids, const char *cmd)
{
    sh_job *j = 0;

    for (int i = 0; i < SH_JOB_MAX; i++)
    {
        if (!g_jobs[i].used)
        {
            j = &g_jobs[i];
            break;
        }
    }
    if (!j)
        return 0;

    /* A shell with no jobs starts numbering at 1 again. */
    if (sh_job_count() == 0)
        g_next_id = 1;

    j->used = 1;
    j->id = g_next_id++;
    j->pgid = pgid;
    j->npids = 0;
    for (int i = 0; i < npids && i < SH_JOB_PIDS; i++)
    {
        if (pids[i] > 0)
            j->pids[j->npids++] = pids[i];
    }
    j->state = SH_JOB_RUNNING;
    job_copy(j->cmd, SH_JOB_CMD_MAX, cmd ? cmd : "");
    return j;
}

sh_job *sh_job_by_pgid(int pgid)
{
    for (int i = 0; i < SH_JOB_MAX; i++)
    {
        if (g_jobs[i].used && g_jobs[i].pgid == pgid)
            return &g_jobs[i];
    }
    return 0;
}

sh_job *sh_job_by_pid(int pid)
{
    for (int i = 0; i < SH_JOB_MAX; i++)
    {
        sh_job *j = &g_jobs[i];

        if (!j->used)
            continue;
        for (int k = 0; k < j->npids; k++)
        {
            if (j->pids[k] == pid)
                return j;
        }
    }
    return 0;
}

/* Newest live job except @skip. */
static sh_job *job_newest(const sh_job *skip)
{
    sh_job *best = 0;

    for (int i = 0; i < SH_JOB_MAX; i++)
    {
        sh_job *j = &g_jobs[i];

        if (!j->used || j == skip)
            continue;
        if (!best || j->id > best->id)
            best = j;
    }
    return best;
}

sh_job *sh_job_current(void)
{
    return job_newest(0);
}

sh_job *sh_job_previous(void)
{
    return job_newest(sh_job_current());
}

sh_job *sh_job_find(const char *arg)
{
    if (!arg || !*arg || job_strcmp(arg, "%") == 0 ||
        job_strcmp(arg, "%+") == 0 || job_strcmp(arg, "%%") == 0)
        return sh_job_current();
    if (job_strcmp(arg, "%-") == 0)
        return sh_job_previous();

    if (arg[0] == '%')
    {
        const char *p = arg + 1;

        if (*p == '?')
        {
            sh_job *best = 0;

            for (int i = 0; i < SH_JOB_MAX; i++)
            {
                sh_job *j = &g_jobs[i];

                if (j->used && job_contains(j->cmd, p + 1) &&
                    (!best || j->id > best->id))
                    best = j;
            }
            return best;
        }
        if (*p >= '0' && *p <= '9')
        {
            const int id = job_parse_int(p);

            for (int i = 0; i < SH_JOB_MAX; i++)
            {
                if (g_jobs[i].used && g_jobs[i].id == id)
                    return &g_jobs[i];
            }
            return 0;
        }
        {
            sh_job *best = 0;

            for (int i = 0; i < SH_JOB_MAX; i++)
            {
                sh_job *j = &g_jobs[i];

                if (j->used && job_strncmp(j->cmd, p, job_strlen(p)) == 0 &&
                    (!best || j->id > best->id))
                    best = j;
            }
            return best;
        }
    }

    {
        const int n = job_parse_int(arg);

        if (n < 0)
            return 0;
        for (int i = 0; i < SH_JOB_MAX; i++)
        {
            sh_job *j = &g_jobs[i];

            if (!j->used)
                continue;
            if (j->pgid == n)
                return j;
            for (int k = 0; k < j->npids; k++)
            {
                if (j->pids[k] == n)
                    return j;
            }
        }
    }
    return 0;
}

int sh_job_note(sh_job *j, int pid, sh_job_event event)
{
    if (!j || !j->used)
        return 0;

    if (event == SH_JOB_EVENT_STOP)
    {
        if (j->state == SH_JOB_STOPPED)
            return 0;
        j->state = SH_JOB_STOPPED;
        return 1;
    }
    if (event == SH_JOB_EVENT_CONTINUE)
    {
        if (j->state == SH_JOB_RUNNING)
            return 0;
        j->state = SH_JOB_RUNNING;
        return 1;
    }

    for (int i = 0; i < j->npids; i++)
    {
        if (j->pids[i] != pid)
            continue;
        for (int k = i; k + 1 < j->npids; k++)
            j->pids[k] = j->pids[k + 1];
        j->npids--;
        break;
    }
    if (j->npids == 0)
    {
        sh_job_remove(j);
        return 1;
    }
    return 0;
}

void sh_job_set_running(sh_job *j)
{
    if (j && j->used)
        j->state = SH_JOB_RUNNING;
}

void sh_job_remove(sh_job *j)
{
    if (!j)
        return;
    j->used = 0;
    j->npids = 0;
    j->cmd[0] = '\0';
}

int sh_job_count(void)
{
    int n = 0;

    for (int i = 0; i < SH_JOB_MAX; i++)
    {
        if (g_jobs[i].used)
            n++;
    }
    return n;
}

sh_job *sh_job_at(int index)
{
    if (index < 0)
        return 0;
    for (int i = 0; i < SH_JOB_MAX; i++)
    {
        if (!g_jobs[i].used)
            continue;
        if (index == 0)
            return &g_jobs[i];
        index--;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Formatting                                                         */
/* ------------------------------------------------------------------ */

typedef struct
{
    char *buf;
    int cap;
    int len;
    int overflow;
} job_writer;

static void job_put(job_writer *w, char c)
{
    if (w->len >= w->cap - 1)
    {
        w->overflow = 1;
        return;
    }
    w->buf[w->len++] = c;
}

static void job_puts(job_writer *w, const char *s)
{
    while (*s)
        job_put(w, *s++);
}

static void job_put_int(job_writer *w, int v)
{
    char digits[12];
    int n = 0;

    if (v < 0)
    {
        job_put(w, '-');
        v = -v;
    }
    do
    {
        digits[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v > 0);
    while (n > 0)
        job_put(w, digits[--n]);
}

int sh_job_format(const sh_job *j, char *buf, int cap)
{
    job_writer w = { buf, cap, 0, 0 };
    const char *state;
    char mark = ' ';

    if (!j || !j->used || !buf || cap <= 0)
        return -1;

    if (j == sh_job_current())
        mark = '+';
    else if (j == sh_job_previous())
        mark = '-';

    state = j->state == SH_JOB_STOPPED ? "Stopped" : "Running";

    job_put(&w, '[');
    job_put_int(&w, j->id);
    job_put(&w, ']');
    job_put(&w, mark);
    job_puts(&w, "  ");
    for (int i = 0; state[i]; i++)
        job_put(&w, state[i]);
    for (int i = job_strlen(state); i < 8; i++)
        job_put(&w, ' ');
    job_puts(&w, "  ");
    job_puts(&w, j->cmd);
    job_put(&w, '\n');

    if (w.overflow)
        return -1;
    buf[w.len] = '\0';
    return w.len;
}
