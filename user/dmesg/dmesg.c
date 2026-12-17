// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdio.h>
#include <unistd.h>
#include <string.h>

int main(void)
{
    char buf[4096];
    int n = dmesg(buf, sizeof(buf));
    if (n < 0)
    {
        printf("dmesg: failed (%d)\n", n);
        return 1;
    }
    printf("%s\n", buf);
    return 0;
}
