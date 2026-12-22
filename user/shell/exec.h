// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/shell/exec.h - executor and builtin table of the MUPIX shell.
 */
#ifndef SH_EXEC_H
#define SH_EXEC_H

/* Parse and execute one line.  Returns the exit status of the last command. */
int sh_exec_line(const char *line);

/* Builtin table accessors (used by TAB completion in line.c). */
int sh_builtin_count(void);
const char *sh_builtin_name(int i);

/* Set by the `exit` builtin; the main loop stops when it is non-zero. */
int sh_should_exit(void);

/* $? - status of the most recently completed line. */
extern int sh_last_status;

/* Read a shell variable (used by TAB completion for PATH). */
const char *sh_env_get(const char *name);

/*
 * Terminal job control (plan 00 H3/H6/H7).  sh_job_control_init() makes
 * the shell its own process group and takes the console terminal when fd 0
 * is a tty; otherwise everything below is a no-op and commands just fork
 * and wait.  sh_job_reap() is called at the prompt to collect background
 * jobs, sh_job_cleanup() hangs them up on shell exit.
 */
void sh_job_control_init(void);
void sh_job_reap(void);
void sh_job_cleanup(void);

#endif /* SH_EXEC_H */
