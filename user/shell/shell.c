// user/shell/shell.c - Userspace version
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>

static const char *skip_spaces(const char *s)
{
    while (*s == ' ')
        s++;
    return s;
}

/* Strip trailing spaces in place and return @s. */
static char *trim_end(char *s)
{
    size_t len = strlen(s);

    while (len > 0 && s[len - 1] == ' ')
        s[--len] = '\0';
    return s;
}

/*
 * Report why a namespace mutation failed.  The syscall layer only returns
 * -1, so the shell re-stats the path and its parent to give the useful
 * cases a clear message instead of a generic error.
 */
static void report_path_error(const char *cmd, const char *path,
                              const char *action)
{
    struct mupix_stat st;
    char parent[256];
    const char *slash;
    size_t plen;

    if (stat(path, &st) == 0)
    {
        if (st.type == MUPIX_S_IFDIR)
            printf("%s: %s: is a directory\n", cmd, path);
        else
            printf("%s: %s: read-only filesystem or permission denied\n",
                   cmd, path);
        return;
    }

    slash = path + strlen(path);
    while (slash > path && *slash != '/')
        slash--;
    if (*slash == '/')
    {
        plen = (size_t)(slash - path);
        if (plen == 0)
            plen = 1;
        if (plen >= sizeof(parent))
            plen = sizeof(parent) - 1;
        memcpy(parent, path, plen);
        parent[plen] = '\0';
        if (stat(parent, &st) < 0)
        {
            printf("%s: %s: no such file or directory\n", cmd, path);
            return;
        }
        if (st.type != MUPIX_S_IFDIR)
        {
            printf("%s: %s: not a directory\n", cmd, path);
            return;
        }
    }

    printf("%s: %s: cannot %s: read-only filesystem or permission denied\n",
           cmd, path, action);
}

static void cmd_ls(const char *arg)
{
    /* No argument lists the working directory ("." is the cwd). */
    const char *path = (*arg != '\0') ? arg : ".";
    struct mupix_stat st;
    char name[256];
    int fd;

    if (stat(path, &st) < 0)
    {
        printf("ls: %s: no such file or directory\n", path);
        return;
    }
    if (st.type != MUPIX_S_IFDIR)
    {
        printf("ls: %s: not a directory\n", path);
        return;
    }

    fd = open(path, O_RDONLY);
    if (fd < 0)
    {
        printf("ls: %s: cannot open\n", path);
        return;
    }

    while (readdir(fd, name, sizeof(name)) == 0)
        printf("%s\n", name);

    close(fd);
}

static void cmd_cat(const char *arg)
{
    const char *path = skip_spaces(arg);
    struct mupix_stat st;
    char buf[512];
    int fd;
    int n;

    if (*path == '\0')
    {
        printf("cat: missing file operand\n");
        return;
    }

    if (stat(path, &st) < 0)
    {
        printf("cat: %s: no such file or directory\n", path);
        return;
    }
    if (st.type == MUPIX_S_IFDIR)
    {
        printf("cat: %s: is a directory\n", path);
        return;
    }

    fd = open(path, O_RDONLY);
    if (fd < 0)
    {
        printf("cat: %s: cannot open\n", path);
        return;
    }

    while ((n = read(fd, buf, sizeof(buf))) > 0)
    {
        int off = 0;

        /* A short write is legal: keep going until the chunk is out. */
        while (off < n)
        {
            int w = write(1, buf + off, n - off);

            if (w <= 0)
                break;
            off += w;
        }
        if (off < n)
        {
            printf("cat: %s: write error\n", path);
            break;
        }
    }
    if (n < 0)
        printf("cat: %s: read error\n", path);

    close(fd);
}

static void cmd_mkdir(const char *arg)
{
    const char *path = skip_spaces(arg);
    struct mupix_stat st;

    if (*path == '\0')
    {
        printf("mkdir: missing operand\n");
        return;
    }
    if (stat(path, &st) == 0)
    {
        printf("mkdir: %s: file exists\n", path);
        return;
    }
    if (mkdir(path) < 0)
        report_path_error("mkdir", path, "create directory");
}

static void cmd_rm(const char *arg)
{
    const char *path = skip_spaces(arg);
    struct mupix_stat st;

    if (*path == '\0')
    {
        printf("rm: missing operand\n");
        return;
    }
    if (stat(path, &st) < 0)
    {
        printf("rm: %s: no such file or directory\n", path);
        return;
    }
    if (st.type == MUPIX_S_IFDIR)
    {
        printf("rm: %s: is a directory\n", path);
        return;
    }
    if (unlink(path) < 0)
        report_path_error("rm", path, "remove");
}

static void cmd_touch(const char *arg)
{
    const char *path = skip_spaces(arg);
    int fd;

    if (*path == '\0')
    {
        printf("touch: missing operand\n");
        return;
    }

    fd = open(path, O_CREAT | O_WRONLY);
    if (fd < 0)
    {
        report_path_error("touch", path, "create");
        return;
    }
    close(fd);
}

/*
 * echo: `echo <text>` prints to the console, `echo <text> > <path>` writes
 * "<text>\n" to the file (O_CREAT|O_TRUNC|O_WRONLY).  Redirection is only
 * accepted for this command.
 */
static void cmd_echo(const char *arg)
{
    const char *text_start = skip_spaces(arg);
    const char *gt = text_start;
    char text[128];
    size_t tlen;
    const char *path;
    int fd;
    int written;

    while (*gt && *gt != '>')
        gt++;

    tlen = (size_t)(gt - text_start);
    if (tlen >= sizeof(text))
        tlen = sizeof(text) - 1;
    memcpy(text, text_start, tlen);
    text[tlen] = '\0';
    trim_end(text);

    if (*gt == '\0')
    {
        printf("%s\n", text);
        return;
    }

    path = skip_spaces(gt + 1);
    if (*path == '\0')
    {
        printf("echo: missing redirection target\n");
        return;
    }

    fd = open(path, O_CREAT | O_TRUNC | O_WRONLY);
    if (fd < 0)
    {
        report_path_error("echo", path, "write");
        return;
    }

    written = write(fd, text, (int)strlen(text));
    if (written >= 0)
        write(fd, "\n", 1);
    close(fd);
}

static void cmd_cd(const char *arg)
{
    const char *path = skip_spaces(arg);

    if (*path == '\0')
        path = "/";

    if (chdir(path) < 0)
    {
        if (errno == ENOTDIR)
            printf("cd: %s: not a directory\n", path);
        else if (errno == ENOENT)
            printf("cd: %s: no such file or directory\n", path);
        else
            printf("cd: %s: cannot change directory (errno %d)\n", path, errno);
    }
}

static void cmd_pwd(void)
{
    char cwd[1024];

    if (getcwd(cwd, sizeof(cwd)) != 0)
        printf("%s\n", cwd);
    else
        printf("pwd: cannot determine working directory (errno %d)\n", errno);
}

static void cmd_rand(void)
{
    uint32_t value = 0;

    if (getrandom(&value, sizeof(value)) != (int)sizeof(value))
    {
        printf("rand: getrandom failed\n");
        return;
    }
    printf("rand: %x\n", value);
}

int main(int argc, char *argv[])
{
    char cmd[128];

    printf("MUPIX Shell v0.1\n");
    printf("Type 'help' for commands.\n");

    while (1)
    {
        syscall(1, (uintptr_t)"> ", 15, 0);
        memset(cmd, 0, sizeof(cmd));
        gets(cmd, sizeof(cmd));

        if (strcmp(cmd, "help") == 0)
        {
            printf("Commands: help, version, printf, clear, ps, mem, dmesg, reboot, shutdown, exit\n");
            printf("          ls [path], cat <path>, cd <path>, pwd\n");
            printf("          mkdir <path>, rm <path>, touch <path>\n");
            printf("          echo <text> [> <path>], id, rand\n");
        }
        else if (strcmp(cmd, "id") == 0)
        {
            printf("uid=%d gid=%d\n", getuid(), getgid());
        }
        else if (strcmp(cmd, "ls") == 0 || memcmp(cmd, "ls ", 3) == 0)
        {
            cmd_ls(skip_spaces(cmd + 2));
        }
        else if (strcmp(cmd, "cat") == 0 || memcmp(cmd, "cat ", 4) == 0)
        {
            cmd_cat(cmd + 3);
        }
        else if (strcmp(cmd, "version") == 0)
        {
            printf("MUPIX v0.5\n");
        }
        else if (strcmp(cmd, "ps") == 0)
        {
            ps();
        }
        else if (strcmp(cmd, "mem") == 0)
        {
            meminfo();
        }
        else if (strcmp(cmd, "rand") == 0)
        {
            cmd_rand();
        }
        else if (strcmp(cmd, "cd") == 0 || memcmp(cmd, "cd ", 3) == 0)
        {
            cmd_cd(cmd + 2);
        }
        else if (strcmp(cmd, "pwd") == 0)
        {
            cmd_pwd();
        }
        else if (strcmp(cmd, "clear") == 0)
        {
            syscall(2, 0, 0, 0);
        }
        else if (strcmp(cmd, "exit") == 0)
        {
            printf("Goodbye!\n");
            return 0;
        }
        else if (strcmp(cmd, "reboot") == 0)
        {

            printf("Rebooting in 30 ticks...\n");
            syscall(8, 30, 0, 0); // sleep
            syscall(9, 0, 0, 0);
            return 0;
        }
        else if (strcmp(cmd, "shutdown") == 0)
        {
            if (shutdown() < 0)
                printf("shutdown: not supported on this platform\n");
        }
        else if (strcmp(cmd, "dmesg") == 0)
        {
            static char logbuf[8193] = {0};

            memset(logbuf, 0, sizeof(logbuf));

            int n = syscall(12, (uintptr_t)logbuf, sizeof(logbuf), 0);

            if (n < 0)
            {
                printf("dmesg: failed to read kernel log\n");
            }
            else if (logbuf[0] == '\0')
            {
                printf("(no kernel messages)\n");
            }
            else
            {
                printf("%s", logbuf);
            }
        }
        else if (memcmp(cmd, "printf ", 7) == 0)
        {
            char *text = cmd + 7;

            int res = syscall(1, (uintptr_t)text, 15, 1);
            if (res < 0)
            {
                printf("printf: failed to print string\n");
            }
        }
        else if (strcmp(cmd, "mkdir") == 0 || memcmp(cmd, "mkdir ", 6) == 0)
        {
            cmd_mkdir(cmd + 5);
        }
        else if (strcmp(cmd, "rm") == 0 || memcmp(cmd, "rm ", 3) == 0)
        {
            cmd_rm(cmd + 2);
        }
        else if (strcmp(cmd, "touch") == 0 || memcmp(cmd, "touch ", 6) == 0)
        {
            cmd_touch(cmd + 5);
        }
        else if (strcmp(cmd, "echo") == 0 || memcmp(cmd, "echo ", 5) == 0)
        {
            cmd_echo(cmd + 4);
        }
        else if (strlen(cmd) > 0)
        {
            printf("Unknown command: %s\n", cmd);
        }
    }

    return 0;
}