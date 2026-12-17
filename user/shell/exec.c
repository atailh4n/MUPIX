// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/shell/exec.c - the MUPIX shell executor.
 *
 * Grammar (see parse.c for the tokenizer):
 *
 *   list     := andor ( ';' andor )*
 *   andor    := pipeline ( ( '&&' | '||' ) pipeline )*
 *   pipeline := command ( '|' command )*
 *   command  := ( word | redirection )+
 *
 * Builtins run in-process at the top level (so cd persists); in a
 * pipeline or command substitution they run in the forked child.
 *
 * ---------------------------------------------------------------------
 * A note on redirection and pipes
 * ---------------------------------------------------------------------
 * Redirection is classic POSIX: the shell opens the file, dup2()s it onto
 * fd 0 (input) or fd 1 (output) and closes the original.  Pipelines dup2()
 * the pipe ends onto 0/1 in the children, and command substitution
 * captures through a pipe installed on fd 1.  There is no inherited-fd
 * convention any more; every program (and printf, which writes fd 1)
 * honours a redirection.
 *
 * Arguments and the environment reach external programs through
 * execve(path, argv, envp): the kernel copies both vectors onto the new
 * program's initial stack on i386 and riscv64 alike.
 */
#include <stdint.h>
#include <stddef.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <sys/utsname.h>

#include "parse.h"
#include "exec.h"

#define SH_MAX_ARGS   32
#define SH_MAX_STAGES 8

#define ENV_MAX  16
#define ENV_NAME 32
#define ENV_VAL  96

typedef struct {
    char name[ENV_NAME];
    char value[ENV_VAL];
    int exported;
} env_entry;

static env_entry g_env[ENV_MAX];
static int g_env_count;

int sh_last_status;
static int g_exit_requested;

/* ------------------------------------------------------------------ */
/* Small helpers (the in-tree libc has no strchr/strncmp/...)          */
/* ------------------------------------------------------------------ */

static int c_strlen(const char *s)
{
    int n = 0;

    while (s && s[n])
        n++;
    return n;
}

static int c_strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

static int c_strncmp(const char *a, const char *b, int n)
{
    for (int i = 0; i < n; i++) {
        if (a[i] != b[i])
            return (unsigned char)a[i] - (unsigned char)b[i];
        if (!a[i])
            return 0;
    }
    return 0;
}

static const char *c_strchr(const char *s, char c)
{
    while (s && *s) {
        if (*s == c)
            return s;
        s++;
    }
    return 0;
}

static void copy_str(char *dst, int cap, const char *src)
{
    int i = 0;

    if (cap <= 0)
        return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static void copy_n(char *dst, int cap, const char *src, int n)
{
    int i = 0;

    if (cap <= 0)
        return;
    while (i < n && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static int parse_int(const char *s)
{
    int v = 0;
    int neg = 0;

    if (!s)
        return 0;
    if (*s == '-') {
        neg = 1;
        s++;
    }
    while (*s >= '0' && *s <= '9')
        v = v * 10 + (*s++ - '0');
    return neg ? -v : v;
}

/* ------------------------------------------------------------------ */
/* Output                                                             */
/* ------------------------------------------------------------------ */

static void write_all(int fd, const char *s, int n)
{
    while (n > 0) {
        int w = write(fd, s, n);

        if (w <= 0)
            break;
        s += w;
        n -= w;
    }
}

static void out_str(const char *s)
{
    write_all(1, s, c_strlen(s));
}

static void err_str(const char *s)
{
    write_all(2, s, c_strlen(s));
}

static void err_cmd(const char *cmd, const char *what, const char *path)
{
    err_str("sh: ");
    err_str(cmd);
    if (path) {
        err_str(": ");
        err_str(path);
    }
    err_str(": ");
    err_str(what);
    err_str("\n");
}

/*
 * Human-readable text for the errno a failed syscall left behind.  The
 * generic message ("cannot create directory") hides the real reason, so
 * every namespace mutation reports the filesystem's answer instead.
 * Unknown or zero errno falls back to @fallback.
 */
static const char *errno_text(int err, const char *fallback)
{
    switch (err) {
    case EROFS:
        return "read-only filesystem";
    case EACCES:
        return "permission denied";
    case ENOENT:
        return "no such file or directory";
    case EEXIST:
        return "file exists";
    case ENOTDIR:
        return "not a directory";
    case EISDIR:
        return "is a directory";
    case ENOSPC:
        return "no space left on device";
    case ENOTEMPTY:
        return "directory not empty";
    case ENAMETOOLONG:
        return "file name too long";
    default:
        return fallback;
    }
}

/* ------------------------------------------------------------------ */
/* Environment                                                        */
/* ------------------------------------------------------------------ */

static env_entry *env_find_n(const char *name, int n)
{
    for (int i = 0; i < g_env_count; i++) {
        if (c_strlen(g_env[i].name) == n &&
            c_strncmp(g_env[i].name, name, n) == 0)
            return &g_env[i];
    }
    return 0;
}

static env_entry *env_find(const char *name)
{
    return env_find_n(name, c_strlen(name));
}

static const char *env_get(const char *name)
{
    env_entry *e = env_find(name);

    return e ? e->value : 0;
}

const char *sh_env_get(const char *name)
{
    return env_get(name);
}

static void env_set_n(const char *name, int nlen, const char *val, int vlen,
                      int exported)
{
    env_entry *e = env_find_n(name, nlen);

    if (!e) {
        if (g_env_count >= ENV_MAX)
            return;
        e = &g_env[g_env_count++];
        copy_n(e->name, ENV_NAME, name, nlen);
        e->value[0] = '\0';
        e->exported = 0;
    }
    copy_n(e->value, ENV_VAL, val, vlen);
    if (exported)
        e->exported = 1;
}

static void env_set(const char *name, const char *value, int exported)
{
    env_set_n(name, c_strlen(name), value, c_strlen(value), exported);
}

static void env_unset(const char *name)
{
    int n = c_strlen(name);

    for (int i = 0; i < g_env_count; i++) {
        if (c_strlen(g_env[i].name) == n &&
            c_strncmp(g_env[i].name, name, n) == 0) {
            for (int j = i; j + 1 < g_env_count; j++)
                g_env[j] = g_env[j + 1];
            g_env_count--;
            return;
        }
    }
}

/* Build the NULL-terminated envp array passed to execve. */
static char g_envp_buf[ENV_MAX][ENV_NAME + ENV_VAL + 2];
static char *g_envp[ENV_MAX + 1];

static char *const *build_envp(void)
{
    int n = 0;

    for (int i = 0; i < g_env_count; i++) {
        int k = 0;

        if (!g_env[i].exported)
            continue;
        for (const char *p = g_env[i].name; *p; p++)
            g_envp_buf[n][k++] = *p;
        g_envp_buf[n][k++] = '=';
        for (const char *p = g_env[i].value; *p; p++)
            g_envp_buf[n][k++] = *p;
        g_envp_buf[n][k] = '\0';
        g_envp[n] = g_envp_buf[n];
        n++;
    }
    g_envp[n] = 0;
    return g_envp;
}

static void env_init(void)
{
    g_env_count = 0;
    env_set("PATH", "/", 1);
}

/* ------------------------------------------------------------------ */
/* Builtins                                                           */
/* ------------------------------------------------------------------ */

typedef int (*builtin_fn)(int argc, char **argv);

static int b_cd(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "/";

    if (chdir(path) < 0) {
        if (errno == ENOTDIR)
            err_cmd("cd", "not a directory", path);
        else if (errno == ENOENT)
            err_cmd("cd", "no such file or directory", path);
        else
            err_cmd("cd", "cannot change directory", path);
        return 1;
    }
    return 0;
}

static int b_pwd(int argc, char **argv)
{
    char cwd[1024];

    (void)argc;
    (void)argv;
    if (!getcwd(cwd, sizeof(cwd))) {
        err_str("pwd: cannot determine working directory\n");
        return 1;
    }
    out_str(cwd);
    out_str("\n");
    return 0;
}

static int b_export(int argc, char **argv)
{
    if (argc == 1) {
        for (int i = 0; i < g_env_count; i++) {
            out_str(g_env[i].name);
            out_str("=");
            out_str(g_env[i].value);
            out_str("\n");
        }
        return 0;
    }

    for (int i = 1; i < argc; i++) {
        const char *eq = c_strchr(argv[i], '=');

        if (eq) {
            const int nlen = (int)(eq - argv[i]);
            env_set_n(argv[i], nlen, eq + 1, c_strlen(eq + 1), 1);
        } else {
            env_entry *e = env_find(argv[i]);

            if (e)
                e->exported = 1;
            else
                env_set(argv[i], "", 1);
        }
    }
    return 0;
}

static int b_unset(int argc, char **argv)
{
    for (int i = 1; i < argc; i++)
        env_unset(argv[i]);
    return 0;
}

static int b_exit(int argc, char **argv)
{
    g_exit_requested = 1;
    return argc > 1 ? parse_int(argv[1]) : sh_last_status;
}

static int b_version(int argc, char **argv)
{
    struct utsname u;

    (void)argc;
    (void)argv;
    if (uname(&u) == 0)
        printf("%s %s (%s)\n", u.sysname, u.version, u.machine);
    else
        out_str("version: uname failed\n");
    return 0;
}

static int b_help(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    out_str("Builtins: cd pwd export unset exit help version echo true false\n");
    out_str("          mkdir rm touch clear reboot shutdown\n");
    out_str("Programs: ps kill ls cat id ed install dmesg mem ...\n");
    out_str("Programs are found through PATH (default \"/\").\n");
    out_str("Operators: | > >> < && || ;  and $(...) substitution.\n");
    return 0;
}

static int b_echo(int argc, char **argv)
{
    int i = 1;
    int newline = 1;
    int first = 1;

    if (i < argc && c_strcmp(argv[i], "-n") == 0) {
        newline = 0;
        i++;
    }
    for (; i < argc; i++) {
        if (!first)
            out_str(" ");
        out_str(argv[i]);
        first = 0;
    }
    if (newline)
        out_str("\n");
    return 0;
}

static int b_true(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    return 0;
}

static int b_false(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    return 1;
}

static int b_mkdir(int argc, char **argv)
{
    if (argc < 2) {
        err_str("mkdir: missing operand\n");
        return 1;
    }
    if (mkdir(argv[1]) < 0) {
        err_cmd("mkdir", errno_text(errno, "cannot create directory"),
                argv[1]);
        return 1;
    }
    return 0;
}

static int b_rm(int argc, char **argv)
{
    struct mupix_stat st;

    if (argc < 2) {
        err_str("rm: missing operand\n");
        return 1;
    }
    if (stat(argv[1], &st) < 0) {
        err_cmd("rm", errno_text(errno, "cannot stat"), argv[1]);
        return 1;
    }
    if (st.type == MUPIX_S_IFDIR) {
        err_cmd("rm", "is a directory", argv[1]);
        return 1;
    }
    if (unlink(argv[1]) < 0) {
        err_cmd("rm", errno_text(errno, "cannot remove"), argv[1]);
        return 1;
    }
    return 0;
}

static int b_touch(int argc, char **argv)
{
    int fd;

    if (argc < 2) {
        err_str("touch: missing operand\n");
        return 1;
    }
    fd = open(argv[1], O_CREAT | O_WRONLY);
    if (fd < 0) {
        err_cmd("touch", errno_text(errno, "cannot create"), argv[1]);
        return 1;
    }
    close(fd);
    return 0;
}

static int b_reboot(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    out_str("System rebooting...\n");
    /* write(2) only hands the line to the console server: give it a tick
     * to drain it before the kernel resets the machine. */
    sleep(1);
    syscall(9, 0, 0, 0); /* reboot */
    err_str("reboot: not supported\n");
    return 1;
}

static int b_shutdown(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    out_str("System shutting down...\n");
    /* write(2) only hands the line to the console server: give it a tick
     * to drain it before the kernel powers the machine off. */
    sleep(1);
    if (shutdown() < 0) {
        err_str("shutdown: not supported on this platform\n");
        return 1;
    }
    return 0;
}

static int b_clear(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    syscall(2, 0, 0, 0);
    return 0;
}

typedef struct {
    const char *name;
    builtin_fn fn;
} builtin;

static const builtin g_builtins[] = {
    { "cd", b_cd },
    { "pwd", b_pwd },
    { "export", b_export },
    { "unset", b_unset },
    { "exit", b_exit },
    { "help", b_help },
    { "version", b_version },
    { "echo", b_echo },
    { "true", b_true },
    { "false", b_false },
    { "mkdir", b_mkdir },
    { "rm", b_rm },
    { "touch", b_touch },
    { "clear", b_clear },
    { "reboot", b_reboot },
    { "shutdown", b_shutdown },
};

#define NBUILTINS ((int)(sizeof(g_builtins) / sizeof(g_builtins[0])))

int sh_builtin_count(void)
{
    return NBUILTINS;
}

const char *sh_builtin_name(int i)
{
    return (i >= 0 && i < NBUILTINS) ? g_builtins[i].name : 0;
}

static builtin_fn find_builtin(const char *name)
{
    for (int i = 0; i < NBUILTINS; i++) {
        if (c_strcmp(g_builtins[i].name, name) == 0)
            return g_builtins[i].fn;
    }
    return 0;
}

int sh_should_exit(void)
{
    return g_exit_requested;
}

/* ------------------------------------------------------------------ */
/* Expansion callbacks                                                */
/* ------------------------------------------------------------------ */

static int var_cb(void *ctx, const char *name, size_t nlen,
                  char *out, size_t cap)
{
    (void)ctx;

    if (nlen == 1 && name[0] == '?') {
        char buf[16];

        itoa(sh_last_status, buf);
        int n = c_strlen(buf);

        if ((size_t)n > cap)
            n = (int)cap;
        for (int i = 0; i < n; i++)
            out[i] = buf[i];
        return n;
    }

    {
        env_entry *e = env_find_n(name, (int)nlen);
        int n;

        if (!e)
            return 0;
        n = c_strlen(e->value);
        if ((size_t)n > cap)
            n = (int)cap;
        for (int i = 0; i < n; i++)
            out[i] = e->value[i];
        return n;
    }
}

static int move_fd(int fd, int target);
static int wait_pid(int pid, int *status);

/* Forward declaration: command substitution parses a nested line. */
int sh_exec_line(const char *line);

static int cmdsub_cb(void *ctx, const char *cmd, size_t clen,
                     char *out, size_t cap)
{
    char line[SH_WORD_CAP];
    int pfd[2];
    int pid;
    int total = 0;
    int st;

    (void)ctx;
    if (!cap)
        return 0;
    copy_n(line, sizeof(line), cmd, (int)clen);

    if (pipe2(pfd, 0) < 0)
        return -1;

    pid = fork();
    if (pid == 0) {
        close(pfd[0]);
        /* Capture everything the nested line writes to fd 1. */
        move_fd(pfd[1], 1);
        sh_exec_line(line);
        /* Close the write end before exiting: a zombie keeps its handle
         * table until the parent reaps it, and the parent is reading the
         * pipe right now. */
        close(1);
        exit(0);
    }
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }

    close(pfd[1]);
    for (;;) {
        char tmp[128];
        int n = read(pfd[0], tmp, sizeof(tmp));

        if (n <= 0)
            break;
        for (int i = 0; i < n; i++) {
            if (total < (int)cap)
                out[total++] = tmp[i];
        }
    }
    close(pfd[0]);
    wait_pid(pid, &st);

    while (total > 0 && out[total - 1] == '\n')
        total--;
    return total;
}

/* ------------------------------------------------------------------ */
/* Command execution                                                  */
/* ------------------------------------------------------------------ */

typedef struct {
    char *argv[SH_MAX_ARGS + 1];
    int argc;
    char *in_path;
    char *out_path;
    int out_append;
} simple_cmd;

static int parse_simple(sh_parse *p, int start, int end, simple_cmd *sc)
{
    sc->argc = 0;
    sc->in_path = 0;
    sc->out_path = 0;
    sc->out_append = 0;

    for (int i = start; i < end; i++) {
        sh_token *t = &p->tok[i];

        if (t->kind == SH_TOK_WORD) {
            if (sc->argc >= SH_MAX_ARGS) {
                err_str("sh: too many arguments\n");
                return -1;
            }
            sc->argv[sc->argc++] = (char *)sh_token_text(p, t);
            continue;
        }

        if (t->kind == SH_TOK_GT || t->kind == SH_TOK_GTGT ||
            t->kind == SH_TOK_LT) {
            if (i + 1 >= end || p->tok[i + 1].kind != SH_TOK_WORD) {
                err_str("sh: missing redirection target\n");
                return -1;
            }
            if (t->kind == SH_TOK_LT) {
                sc->in_path = (char *)sh_token_text(p, &p->tok[++i]);
            } else {
                sc->out_path = (char *)sh_token_text(p, &p->tok[++i]);
                sc->out_append = (t->kind == SH_TOK_GTGT);
            }
            continue;
        }

        err_str("sh: syntax error\n");
        return -1;
    }
    sc->argv[sc->argc] = 0;
    return 0;
}

/* dup2 fd to target and close the original unless it already is target. */
static int move_fd(int fd, int target)
{
    int r;

    if (fd == target)
        return target;
    r = dup2(fd, target);
    close(fd);
    return r;
}

/*
 * Wait until @pid itself is reaped.
 *
 * wait(2) is process-oriented and returns ANY exited child, not
 * necessarily ours.  The shell has long-lived children (consrv, blksrv,
 * fssrv) and some that exit at boot (netsrv on i386), so a single wait()
 * after a command could reap a stale server zombie and return before the
 * command finished - which is exactly how the next prompt got printed
 * ahead of ls/ps output.  Reap unrelated children in a loop until the
 * child we forked comes back.
 */
static int wait_pid(int pid, int *status)
{
    for (;;) {
        int st = 0;
        int r = wait(&st);

        if (r < 0)
            return -1;
        if (r == pid) {
            if (status)
                *status = st;
            return r;
        }
    }
}

/* Saved standard descriptors for an in-process (builtin) redirection. */
typedef struct {
    int saved_in;
    int saved_out;
} redir_state;

/*
 * Apply the command's redirections the POSIX way: open the file, dup2 it
 * onto 0 or 1, close the original.  The previous 0/1 are saved with dup()
 * so restore_redirs() can put them back around an in-process builtin.
 */
static void restore_redirs(redir_state *rs);

static int apply_redirs(const simple_cmd *sc, redir_state *rs)
{
    rs->saved_in = -1;
    rs->saved_out = -1;

    if (sc->in_path) {
        int fd = open(sc->in_path, O_RDONLY);

        if (fd < 0) {
            err_cmd("sh", "cannot open", sc->in_path);
            return -1;
        }
        rs->saved_in = dup(0);
        if (rs->saved_in < 0 || (fd != 0 && dup2(fd, 0) < 0)) {
            err_cmd("sh", "cannot redirect", sc->in_path);
            if (rs->saved_in >= 0) {
                close(rs->saved_in);
                rs->saved_in = -1;
            }
            close(fd);
            return -1;
        }
        if (fd != 0)
            close(fd);
    }

    if (sc->out_path) {
        const int flags = O_WRONLY | O_CREAT |
                          (sc->out_append ? O_APPEND : O_TRUNC);
        int fd = open(sc->out_path, flags);

        if (fd < 0) {
            err_cmd("sh", "cannot create", sc->out_path);
            restore_redirs(rs);
            return -1;
        }
        rs->saved_out = dup(1);
        if (rs->saved_out < 0 || (fd != 1 && dup2(fd, 1) < 0)) {
            err_cmd("sh", "cannot redirect", sc->out_path);
            if (rs->saved_out >= 0) {
                close(rs->saved_out);
                rs->saved_out = -1;
            }
            close(fd);
            restore_redirs(rs);
            return -1;
        }
        if (fd != 1)
            close(fd);
    }
    return 0;
}

static void restore_redirs(redir_state *rs)
{
    if (rs->saved_in >= 0) {
        dup2(rs->saved_in, 0);
        close(rs->saved_in);
        rs->saved_in = -1;
    }
    if (rs->saved_out >= 0) {
        dup2(rs->saved_out, 1);
        close(rs->saved_out);
        rs->saved_out = -1;
    }
}

/*
 * Resolve and exec an external program.  On i386 execve() matches the
 * exact basename in MUPIXFS, so the bare name is tried first there; on
 * riscv64 the VFS resolves the path, so PATH entries are tried first.
 */
static void exec_external(char **argv)
{
    const char *name = argv[0];
    char *const *envp = build_envp();
    char cand[512];
    int saw_file = 0;
    int try_bare_first = (sizeof(void *) == 4);

    if (c_strchr(name, '/')) {
        execve(name, argv, envp);
        saw_file = 1;
    } else {
        const char *path = env_get("PATH");

        if (!path || !*path)
            path = "/";

        if (try_bare_first) {
            /* i386: execve matches the exact basename in MUPIXFS. */
            struct mupix_stat st;

            if (stat(name, &st) == 0)
                saw_file = 1;
            execve(name, argv, envp);
        } else {
            /* riscv64: resolve dir/name through the VFS, then the cwd. */
            const char *q = path;

            for (;;) {
                const char *colon = c_strchr(q, ':');
                const int dlen = colon ? (int)(colon - q) : c_strlen(q);
                int k = 0;

                /*
                 * Join rule: the entry and the program name are joined
                 * with exactly one '/' -- a trailing '/' on the entry is
                 * not doubled, so "/" + "id" is "/id", and "a/b/" +
                 * "id" is "a/b/id".  An entry with no trailing slash
                 * still gets one separator ("a/b" + "id" = "a/b/id").
                 * An empty entry means the current directory, i.e. the
                 * bare name, handled below.
                 */
                if (dlen > 0) {
                    for (int i = 0; i < dlen && k < (int)sizeof(cand) - 2; i++)
                        cand[k++] = q[i];
                    if (cand[k - 1] != '/')
                        cand[k++] = '/';
                }
                for (int i = 0; name[i] && k < (int)sizeof(cand) - 1; i++)
                    cand[k++] = name[i];
                cand[k] = '\0';

                {
                    struct mupix_stat st;

                    if (stat(cand, &st) == 0)
                        saw_file = 1;
                }
                execve(cand, argv, envp);

                if (!colon)
                    break;
                q = colon + 1;
            }
            execve(name, argv, envp);
        }
    }

    if (saw_file)
        err_cmd(name, "permission denied or not executable", 0);
    else
        err_cmd(name, "command not found", 0);
    exit(saw_file ? 126 : 127);
}

/*
 * Run one simple command in a forked child.  Returns the status the
 * caller should exit() with; never returns for an external program.
 */
static int run_stage_child(sh_parse *p, int start, int end)
{
    simple_cmd sc;
    redir_state rs;
    int st;

    if (parse_simple(p, start, end, &sc) < 0)
        return 2;
    if (apply_redirs(&sc, &rs) < 0)
        return 1;

    if (sc.argc == 0)
        return 0;

    {
        builtin_fn bf = find_builtin(sc.argv[0]);

        if (bf) {
            st = bf(sc.argc, sc.argv);
            return st;
        }
    }

    exec_external(sc.argv);
    return 127; /* unreachable */
}

/* Run a single command: builtins in-process, everything else forked. */
static int run_single(sh_parse *p, int start, int end)
{
    simple_cmd sc;
    int pid;
    int st;

    if (parse_simple(p, start, end, &sc) < 0)
        return 2;

    if (sc.argc > 0) {
        builtin_fn bf = find_builtin(sc.argv[0]);

        if (bf) {
            redir_state rs;

            if (apply_redirs(&sc, &rs) < 0)
                return 1;
            st = bf(sc.argc, sc.argv);
            restore_redirs(&rs);
            return st;
        }
    }

    pid = fork();
    if (pid == 0)
        exit(run_stage_child(p, start, end));
    if (pid < 0) {
        err_str("sh: fork failed\n");
        return 1;
    }
    if (wait_pid(pid, &st) < 0)
        return 1;
    return st;
}

static int run_pipeline(sh_parse *p, int *idx, int end)
{
    int start = *idx;
    int stage_end;
    int prev_read = -1;
    int pids[SH_MAX_STAGES];
    int np = 0;
    int status = 0;
    int has_pipe = 0;

    for (int i = start; i < end; i++) {
        if (p->tok[i].kind == SH_TOK_PIPE) {
            has_pipe = 1;
            break;
        }
        if (p->tok[i].kind == SH_TOK_AND || p->tok[i].kind == SH_TOK_OR ||
            p->tok[i].kind == SH_TOK_SEMI)
            break;
    }

    if (!has_pipe) {
        stage_end = start;
        while (stage_end < end && p->tok[stage_end].kind != SH_TOK_AND &&
               p->tok[stage_end].kind != SH_TOK_OR &&
               p->tok[stage_end].kind != SH_TOK_SEMI)
            stage_end++;
        *idx = stage_end;
        return run_single(p, start, stage_end);
    }

    for (;;) {
        int last;
        int pfd[2] = { -1, -1 };
        int pid;

        stage_end = start;
        while (stage_end < end && p->tok[stage_end].kind != SH_TOK_PIPE &&
               p->tok[stage_end].kind != SH_TOK_AND &&
               p->tok[stage_end].kind != SH_TOK_OR &&
               p->tok[stage_end].kind != SH_TOK_SEMI)
            stage_end++;

        last = (stage_end >= end || p->tok[stage_end].kind != SH_TOK_PIPE);

        if (!last) {
            if (pipe2(pfd, 0) < 0) {
                err_str("sh: pipe failed\n");
                break;
            }
        }

        pid = fork();
        if (pid == 0) {
            /* Wire the pipeline: previous read end -> 0, next write end
             * -> 1.  Command redirections are applied afterwards in
             * run_stage_child, so they win, as in POSIX. */
            if (prev_read >= 0)
                move_fd(prev_read, 0);
            if (!last) {
                close(pfd[0]);
                move_fd(pfd[1], 1);
            }
            exit(run_stage_child(p, start, stage_end));
        }
        if (pid < 0) {
            err_str("sh: fork failed\n");
            if (!last) {
                close(pfd[0]);
                close(pfd[1]);
            }
            break;
        }

        pids[np++] = pid;
        if (prev_read >= 0)
            close(prev_read);
        if (!last) {
            close(pfd[1]);
            prev_read = pfd[0];
        } else {
            prev_read = -1;
        }

        *idx = stage_end;
        if (last)
            break;
        (*idx)++;
        start = *idx;
    }

    for (int i = 0; i < np; i++) {
        int st;

        if (wait_pid(pids[i], &st) >= 0 && i == np - 1)
            status = st;
    }
    if (prev_read >= 0)
        close(prev_read);
    return status;
}

static void skip_pipeline(sh_parse *p, int *idx, int end)
{
    while (*idx < end && p->tok[*idx].kind != SH_TOK_AND &&
           p->tok[*idx].kind != SH_TOK_OR &&
           p->tok[*idx].kind != SH_TOK_SEMI)
        (*idx)++;
}

static int run_andor(sh_parse *p, int *idx, int end)
{
    int status = run_pipeline(p, idx, end);

    while (*idx < end &&
           (p->tok[*idx].kind == SH_TOK_AND ||
            p->tok[*idx].kind == SH_TOK_OR)) {
        const sh_tok_kind op = p->tok[*idx].kind;

        (*idx)++;
        if ((op == SH_TOK_AND && status == 0) ||
            (op == SH_TOK_OR && status != 0))
            status = run_pipeline(p, idx, end);
        else
            skip_pipeline(p, idx, end);
    }
    return status;
}

/*
 * Copy the next top-level ';'-separated segment of line into out.
 * Quotes, escapes, $(...) and ${...} are tracked so their ';' stays in the
 * segment.  Returns 1 when a segment was produced (rest is NULL at the
 * end) and sets *rest past the separator.
 */
static int next_segment(const char *line, char *out, int cap, const char **rest)
{
    int i = 0;
    int o = 0;
    int single = 0;
    int dbl = 0;
    int paren = 0;
    int brace = 0;

    while (line[i]) {
        const char c = line[i];

        if (c == '\\' && !single) {
            if (o < cap - 1)
                out[o++] = c;
            i++;
            if (line[i] && o < cap - 1)
                out[o++] = line[i];
            if (line[i])
                i++;
            continue;
        }

        if (!dbl && c == '\'')
            single = !single;
        else if (!single && c == '"')
            dbl = !dbl;

        if (!single && !dbl) {
            if (c == '$' && line[i + 1] == '(') {
                paren++;
                if (o < cap - 2) {
                    out[o++] = '$';
                    out[o++] = '(';
                }
                i += 2;
                continue;
            }
            if (c == '$' && line[i + 1] == '{') {
                brace++;
                if (o < cap - 2) {
                    out[o++] = '$';
                    out[o++] = '{';
                }
                i += 2;
                continue;
            }
            if (c == ')' && paren > 0)
                paren--;
            else if (c == '}' && brace > 0)
                brace--;
            else if (c == ';' && paren == 0 && brace == 0) {
                out[o] = '\0';
                *rest = line[i + 1] ? &line[i + 1] : 0;
                return 1;
            }
        }

        if (o < cap - 1)
            out[o++] = c;
        i++;
    }

    out[o] = '\0';
    *rest = 0;
    return 1;
}

static int exec_segment(const char *line)
{
    static sh_parse parses[3];
    static int depth;
    sh_expand ex;
    sh_parse *p;
    int i = 0;
    int status = 0;

    if (depth >= 3) {
        err_str("sh: command substitution nested too deeply\n");
        return 1;
    }

    p = &parses[depth];
    ex.ctx = 0;
    ex.var = var_cb;
    ex.cmdsub = cmdsub_cb;

    depth++;
    if (sh_parse_line(p, line, &ex) < 0) {
        err_str("sh: ");
        err_str(p->error ? p->error : "parse error");
        err_str("\n");
        depth--;
        return 2;
    }

    while (i < p->ntoks) {
        status = run_andor(p, &i, p->ntoks);
        if (i < p->ntoks && p->tok[i].kind == SH_TOK_SEMI)
            i++;
        else if (i < p->ntoks)
            i++; /* defensive: never spin on an unexpected token */
    }

    depth--;
    return status;
}

/*
 * Execute one line.  Top-level ';' segments are parsed and executed one at
 * a time so $? reflects the preceding command, not the whole line.
 */
int sh_exec_line(const char *line)
{
    char seg[SH_WORD_CAP];
    const char *rest = line;
    int status = 0;
    int any = 0;

    while (rest) {
        int blank = 1;

        if (!next_segment(rest, seg, sizeof(seg), &rest))
            break;

        for (const char *p = seg; *p; p++) {
            if (*p != ' ' && *p != '\t') {
                blank = 0;
                break;
            }
        }
        if (blank)
            continue;

        status = exec_segment(seg);
        sh_last_status = status;
        any = 1;
    }

    if (!any) {
        sh_last_status = 0;
        return 0;
    }
    return status;
}
