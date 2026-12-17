// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * hello.c - the smallest MUPIX SDK program.
 *
 * Build it with the project's userland flags (see sdk/ABI.md, Appendix A)
 * and it runs on both supported architectures: fd 1 is the console
 * special case handled directly by the write syscall.
 */
#include <unistd.h>

static const char message[] = "hello from the MUPIX SDK\n";

int main(void)
{
    /* write(1, ...) goes straight to the console; the return value is the
     * number of bytes written or -1. */
    write(1, message, (int)(sizeof(message) - 1));
    return 0;
}
