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
            printf("Commands: help, version, clear, exit\n");
        }
        else if (strcmp(cmd, "version") == 0)
        {
            printf("MUPIX v0.4\n");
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
        else if (strlen(cmd) > 0)
        {
            printf("Unknown command: %s\n", cmd);
        }
    }

    return 0;
}