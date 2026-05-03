#include <stdlib.h>

int main()
{
    print("definit: Starting system...\n");

    int pid = fork();
    if (pid == 0)
    {
        print("definit: Hello from user-mode child!\n");
        while (1)
            yield();
    }
    else if (pid > 0)
    {
        print("definit: Spawned child process\n");
        while (1)
            yield();
    }
    else
    {
        print("definit: Fork failed\n");
    }

    while (1)
        ;
}