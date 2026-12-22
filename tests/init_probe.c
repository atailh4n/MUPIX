// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/* A standalone PID 1 for test-init. No config, supervisor or discovery. */
#include <errno.h>
#include <stdio.h>
#include <unistd.h>

int main(void)
{
    if (getpid() == 1 && service_registry_fd() < 0 &&
        service_open("svc", ACCESS_IPC_CALL) < 0 && errno == ENOENT)
        printf("Custom init: PID 1, no registry\n");
    else
        printf("Custom init: FAIL\n");
    for (;;)
        sleep(100);
}
