// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/shell/shell.c - MUPIX interactive shell.
 *
 * The work is split into three pieces:
 *   parse.c  tokenizer (quotes, escapes, $VAR/$?, $(...))
 *   exec.c   executor (lists, && ||, pipelines, redirection, builtins,
 *            PATH lookup, environment, command substitution, job table)
 *   line.c   line editor and TAB completion
 *
 * As of MUPIX 0.7-B, system services (consrv, blksrv, fssrv, netsrv, procsrv)
 * are supervised by persistent PID 1 (user/init).  The shell is a pure
 * interactive session program: exiting or killing it causes PID 1 to spawn
 * a fresh shell without restarting or disturbing any running service.
 *
 * The main loop wires the H1-H7 shell pieces together: persistent history
 * (load at startup, add per accepted line, "!" expansion before execution),
 * the H6 signal discipline (the shell survives its children's ^C/^Z) and
 * the H7 job table (exec.c owns the table and the jobs/fg/bg builtins).
 *
 * The prompt shows the current directory: "mupix:/disk$ ".
 */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "exec.h"
#include "history.h"
#include "line.h"

/*
 * H6: the shell's own signal state.  SIGINT and SIGCONT only mark flags;
 * the line editor is handed g_line_cancel so an interrupted read abandons
 * the line instead of retrying forever.  SIGTSTP/SIGQUIT/SIGTTIN/SIGTTOU
 * are ignored: the shell must never be stopped by its own terminal, and
 * child_setup() gives children the default actions back.
 */
static volatile int g_line_cancel;
static volatile int g_saw_sigint;

static void shell_signal(int sig)
{
    if (sig == SIGINT)
        g_saw_sigint = 1;
    if (sig == SIGINT || sig == SIGCONT)
        g_line_cancel = 1;
}

static void shell_signals_init(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof sa);
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = SIG_IGN;
    sigaction(SIGQUIT, &sa, 0);
    sigaction(SIGTSTP, &sa, 0);
    sigaction(SIGTTIN, &sa, 0);
    sigaction(SIGTTOU, &sa, 0);

    sa.sa_handler = shell_signal;
    sigaction(SIGINT, &sa, 0);
    sigaction(SIGCONT, &sa, 0);
}

/* ------------------------------------------------------------------ */
/* History integration (H1-H3)                                        */
/* ------------------------------------------------------------------ */

static int write_str(const char *s)
{
    int n = (int)strlen(s);

    while (n > 0)
    {
        int w = write(1, s, n);
        if (w <= 0)
            return -1;
        s += w;
        n -= w;
    }
    return 0;
}

static int g_hist_warned;

/* Load $HOME/.mupix_history (or /.mupix_history); a read failure is
 * reported once and leaves the history memory-only. */
static void history_startup(void)
{
    char path[520];

    if (history_path(path, sizeof path, sh_env_get("HOME")) < 0)
        return;
    if (history_load(path) < 0)
    {
        g_hist_warned = 1;
        write_str("sh: cannot read history file\n");
    }
}

/* Record an accepted line and append it to the file right away, so a
 * shell restarted by init keeps everything typed so far. */
static void history_commit(const char *line)
{
    history_add(line);
    if (history_save() < 0 && !g_hist_warned)
    {
        g_hist_warned = 1;
        write_str("sh: cannot write history file\n");
    }
}

/* ------------------------------------------------------------------ */
/* Prompt                                                             */
/* ------------------------------------------------------------------ */

static const char *build_prompt(char *buf, int cap)
{
    char cwd[512];
    const char *prefix = "mupix:";
    const char *suffix = "$ ";
    int k = 0;

    if (!getcwd(cwd, sizeof(cwd)))
    {
        cwd[0] = '/';
        cwd[1] = '\0';
    }

    for (const char *p = prefix; *p && k < cap - 1; p++)
        buf[k++] = *p;
    for (const char *p = cwd; *p && k < cap - 1; p++)
        buf[k++] = *p;
    for (const char *p = suffix; *p && k < cap - 1; p++)
        buf[k++] = *p;
    buf[k] = '\0';
    return buf;
}

int main(int argc, char *argv[])
{
    static char line[1024];
    static char expanded[1024];
    static char prompt[600];

    (void)argc;
    (void)argv;

    shell_signals_init();
    sh_job_control_init();
    history_startup();

    if (write_str("MUPIX Shell v0.3\n") < 0 ||
        write_str("Type 'help' for commands.\n") < 0)
        return 1;

    for (;;)
    {
        int n;
        int changed = 0;

        sh_job_reap();
        build_prompt(prompt, sizeof(prompt));
        if (write_str(prompt) < 0)
            break;

        g_line_cancel = 0;
        n = sh_line_read(line, sizeof(line), prompt, 0, &g_line_cancel);
        if (n == SH_LINE_RUN_INTR)
        {
            /* H6: ^C abandons the line, SIGCONT repaints. */
            write_str(g_saw_sigint ? "^C\n" : "\n");
            g_saw_sigint = 0;
            continue;
        }
        g_saw_sigint = 0;
        if (n < 0)
        {
            /* Ctrl-D on an empty line (or console endpoint closed). */
            write_str("\n");
            break;
        }
        if (n == 0)
            continue;

        /* H3: expand after the read and before execution; a failed
         * expansion runs nothing.  The history entry is the expanded line
         * (so "!!" does not become self-referential), or what was typed
         * when there was nothing to expand. */
        if (history_expand(line, expanded, sizeof(expanded), &changed) < 0)
        {
            history_commit(line);
            write_str("sh: history expansion failed\n");
            continue;
        }
        if (changed)
        {
            write_str(expanded);
            write_str("\n");
        }
        history_commit(changed ? expanded : line);

        sh_exec_line(expanded);
        /* A SIGINT aimed at the foreground job must not leak into the next
         * prompt read (where only the cancel flag matters). */
        g_saw_sigint = 0;
        if (sh_should_exit())
            break;
    }

    sh_job_cleanup();
    history_save();
    return 0;
}
