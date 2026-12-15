// user/shell/shell.c - Userspace version
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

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