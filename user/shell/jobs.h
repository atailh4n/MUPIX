// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/shell/jobs.h - the shell's job table (plan 00 H7).
 *
 * Pure bookkeeping: the table knows job numbers, process groups, member
 * pids and the running/stopped state, but no syscalls and no terminal
 * code.  exec.c owns the process side (fork, waitpid, tcsetpgrp, kill) and
 * feeds the table; the host test drives the same functions without a pty.
 *
 * Jobs are numbered 1, 2, ... in creation order; the numbering restarts
 * at 1 once the table is empty, and a live job keeps its number.  The most
 * recently created job is the "current" one ("+"), the one before it is
 * "-", as in a POSIX shell.
 */
#ifndef SH_JOBS_H
#define SH_JOBS_H

#define SH_JOB_MAX     16   /* jobs tracked at once */
#define SH_JOB_PIDS    8    /* members of one pipeline */
#define SH_JOB_CMD_MAX 128  /* saved command text */

typedef enum
{
    SH_JOB_RUNNING = 0,
    SH_JOB_STOPPED = 1
} sh_job_state;

/* What happened to one member, decoded from a wait(2) status by exec.c. */
typedef enum
{
    SH_JOB_EVENT_EXIT = 0,
    SH_JOB_EVENT_STOP,
    SH_JOB_EVENT_CONTINUE
} sh_job_event;

typedef struct sh_job
{
    int used;
    int id;    /* stable number shown as [id] */
    int pgid;
    int npids;
    int pids[SH_JOB_PIDS];
    sh_job_state state;
    char cmd[SH_JOB_CMD_MAX];
} sh_job;

/* Empty the table and restart numbering at 1. */
void sh_jobs_init(void);

/*
 * Add a running job for @pgid with the member pids @pids[0..npids).
 * Returns the job, or NULL when the table is full.
 */
sh_job *sh_job_add(int pgid, const int *pids, int npids, const char *cmd);

/* Lookups by process group or by any member pid. */
sh_job *sh_job_by_pgid(int pgid);
sh_job *sh_job_by_pid(int pid);

/*
 * Resolve a user argument the way fg/bg/jobs accept it:
 *   NULL, "", "%", "%+", "%%"  the current job
 *   "%-"                      the previous job
 *   "%N"                      job N
 *   "%prefix", "%?text"       newest job whose command matches
 *   "1234"                    the job with that pgid or member pid
 * Returns NULL when nothing matches.
 */
sh_job *sh_job_find(const char *arg);

/* The current ("+") and previous ("-") job, or NULL. */
sh_job *sh_job_current(void);
sh_job *sh_job_previous(void);

/*
 * Record one member event.  A stop marks the job stopped (only the first
 * event of a group changes anything); continue marks it running; exit
 * drops the member and removes the job when it was the last one.
 * Returns 1 when the job's state changed or it was removed, 0 otherwise.
 */
int sh_job_note(sh_job *j, int pid, sh_job_event event);

/* Mark @j running after a SIGCONT delivered by fg/bg. */
void sh_job_set_running(sh_job *j);

/* Remove @j from the table. */
void sh_job_remove(sh_job *j);

/* Number of live jobs and a stable scan over the slots (NULL = end). */
int sh_job_count(void);
sh_job *sh_job_at(int index);

/*
 * Format one status line, e.g. "[1]+  Stopped                 jobtest\n".
 * Returns the length written (without the NUL), or -1 when @cap is too
 * small.
 */
int sh_job_format(const sh_job *j, char *buf, int cap);

#endif /* SH_JOBS_H */
