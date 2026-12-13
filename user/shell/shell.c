// user/shell/shell.c - Userspace version
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

static const char *skip_spaces(const char *s)
{
    while (*s == ' ')
        s++;
    return s;
}

static void cmd_ls(const char *arg)
{
    const char *path = (*arg != '\0') ? arg : "/";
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

    fd = open(path);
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

    fd = open(path);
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

int main(int argc, char *argv[])
{
    char cmd[128];

    printf("MUPIX Shell v0.1\n");
    printf("Type 'help' for commands.\n");

    while (1)
    {
        syscall(1, (uint32_t)"> ", 15, 0);
        memset(cmd, 0, sizeof(cmd));
        gets(cmd, sizeof(cmd));

        if (strcmp(cmd, "help") == 0)
        {
            printf("Commands: help, version, printf, clear, ps, mem, dmesg, reboot, exit\n");
            printf("          ls [path], cat <path>\n");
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
        else if (strcmp(cmd, "dmesg") == 0)
        {
            static char logbuf[8193] = {0};

            memset(logbuf, 0, sizeof(logbuf));

            int n = syscall(12, (uint32_t)logbuf, sizeof(logbuf), 0);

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

            int res = syscall(1, (uint32_t)text, 15, 1);
            if (res < 0)
            {
                printf("printf: failed to print string\n");
            }
        }
        else if (strlen(cmd) > 0)
        {
            printf("Unknown command: %s\n", cmd);
        }
    }

    return 0;
}