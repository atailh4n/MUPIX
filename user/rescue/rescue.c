// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * Example /init without service discovery or a configuration parser.
 * The boot console is already open on 0/1/2. Reap orphaned children too.
 */
#include <errno.h>
#include <stdio.h>
#include <unistd.h>

int main(void)
{
    printf("Rescue init: direct console\n");
    for (;;) {
        int child = fork();
        if (child == 0) {
            char *argv[] = { "/shell", NULL };
            execve(argv[0], argv, NULL);
            printf("Cannot start /shell (errno %d)\n", errno);
            return 1;
        }
        if (child < 0) {
            printf("Cannot fork (errno %d)\n", errno);
        } else {
            int pid;
            do {
                pid = waitpid(-1, NULL, 0);
            } while (pid != child && (pid > 0 || errno == EINTR));
        }

        /* Require an explicit action after exit or a launch failure. */
        printf("Press Enter to start a new shell.\n");
        char key;
        while (read(0, &key, 1) != 1 || (key != '\r' && key != '\n'))
            sleep(1);
    }
}
