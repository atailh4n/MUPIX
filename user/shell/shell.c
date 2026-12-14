/*
 * user/shell/shell.c - MUPIX interactive shell.
 *
 * The work is split into three pieces:
 *   parse.c  tokenizer (quotes, escapes, $VAR/$?, $(...))
 *   exec.c   executor (lists, && ||, pipelines, redirection, builtins,
 *            PATH lookup, environment, command substitution)
 *   line.c   line editor and TAB completion
 *
 * The prompt shows the current directory: "mupix:/disk$ ".
 */
#include <display.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "exec.h"
#include "line.h"

static void write_str(const char *s)
{
    int n = (int)strlen(s);

    while (n > 0) {
        int w = write(1, s, n);

        if (w <= 0)
            break;
        s += w;
        n -= w;
    }
}

static const char *build_prompt(char *buf, int cap)
{
    char cwd[512];
    const char *prefix = "mupix:";
    const char *suffix = "$ ";
    int k = 0;

    if (!getcwd(cwd, sizeof(cwd))) {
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
    static char prompt[600];

    (void)argc;
    (void)argv;

    /*
     * Display boot: init inherited the display capability from the kernel
     * and exec'd this shell, so fd 3 is a display object.  Hand the session
     * to the display server; a normal boot has no such descriptor and stays
     * in the shell.  (user/init/init.c is deliberately unchanged: the
     * decision lives here because init always execs the shell.)
     */
#if CONFIG_DISPLAY_DEMO
    /*
     * The display session is a demo: it takes over the shell and powers
     * the machine off when its client exits.  Off by default;
     * `make ENABLE_DISPLAY_DEMO=1` enables it.
     */
    struct mupix_display_info dinfo;
    if (display_info(MUPIX_DISPLAY_FD, &dinfo) == 0) {
        char *args[] = { "dispsrv", NULL };

        execve("dispsrv", args, NULL);
        write_str("shell: cannot exec dispsrv, continuing\n");
    }
#else
    (void)0;
#endif

    write_str("MUPIX Shell v0.2\n");
    write_str("Type 'help' for commands.\n");

    for (;;) {
        int n;

        build_prompt(prompt, sizeof(prompt));
        write_str(prompt);

        n = sh_line_read(line, sizeof(line), prompt, 0);
        if (n < 0) { /* Ctrl-D on an empty line */
            write_str("\n");
            break;
        }
        if (n == 0)
            continue;

        sh_exec_line(line);
        if (sh_should_exit())
            break;
    }

    return 0;
}
