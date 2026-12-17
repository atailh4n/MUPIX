/* SPDX-License-Identifier: GPL-2.0-only */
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

#endif /* SH_EXEC_H */
