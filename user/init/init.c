#include <stdio.h> // libc printf
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char *argv[])
{
    printf("definit: Starting interactive shell...\n");

    int pid = fork();

    if (pid == 101) // Everything starts after 100
    {
        // Child: exec shell
        char *argv[] = {"shell", NULL};
        execve("shell", argv, NULL);
        printf("definit: exec failed!");
        exit(1);
    }
    else if (pid > 0)
    {
        // Parent: wait for shell to exit
        int status;
        wait(&status);
        printf("definit: Shell exited with status %d, respawning...", status);
    }
    else
    {
        printf("definit: fork failed!");
    }

    return 0;
}