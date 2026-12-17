// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * hello.c - the smallest useful musl program on MUPIX: write(2) + exit.
 *
 * Built and linked by musl/build.sh against musl's crt1.o and libc.a.
 * No stdio, no malloc: this only proves that musl's startup (argument
 * block, TLS) and the raw syscall path (SYS_write -> MUPIX writefd,
 * SYS_exit_group -> MUPIX exit) work.
 */
#include <unistd.h>

int main(void)
{
    static const char msg[] = "hello from musl on MUPIX\n";

    write(1, msg, sizeof(msg) - 1);
    return 0;
}
