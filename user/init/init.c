#include <stdlib.h>

int main() {
    print("definit: Starting system...\n");
    
    int pid = fork();
    if (pid == 0) {
        // In a real system we would exec a shell here.
        // For now, let's just print something from user mode.
        print("definit: Hello from user-mode child!\n");
        while(1) {
            yield();
        }
    } else if (pid > 0) {
        print("definit: Spawned child process\n");
        while(1) {
            yield();
        }
    } else {
        print("definit: Fork failed\n");
    }

    return 0;
}
