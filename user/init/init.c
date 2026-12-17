// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdio.h>
#include <stdlib.h>
#include "unistd.h"

int main(const int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    printf("definit: Starting interactive shell...\n");

    char *args[] = { "shell", NULL };
    int rc = execve("shell", args, NULL);
    if (rc < 0)
    {
        printf("definit: execve failed!\\n");
        return 1;
    }

    return 0;
}
