// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * printf.c - formatted output and the heap.
 *
 * printf(3) exercises musl's stdio (buffered writes flushed at exit) and
 * malloc(3) exercises musl's allocator (mallocng), which gets its pages
 * from mmap/brk - so a correct output proves the MUPIX mmap/munmap path
 * works for a real allocator, not just for a hand-written test.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * A thread-local variable forces a PT_TLS segment into the executable.
 * musl finds it through AT_PHDR + AT_PHNUM (the program headers are mapped
 * by the first PT_LOAD) and copies it into the TLS block it allocates for
 * the main thread, whose address it puts in tp.  A wrong AT_PHDR would
 * make this variable read as garbage or fault.
 */
_Thread_local int tls_counter;

int main(void)
{
    char *p = malloc(64);

    if (!p)
    {
        printf("malloc failed\n");
        return 1;
    }

    for (int i = 0; i < 63; i++)
        p[i] = (char)('a' + i % 26);
    p[63] = '\0';

    printf("printf: int %d, string %s, char %c, hex %#x\n", 42, p, 'Z', 0xbeef);
    printf("printf: %5.2f %-8s|%08ld\n", 3.14159, "left", 123456L);

    free(p);

    /* A second round churns the allocator (free/alloc reuse). */
    for (int i = 0; i < 16; i++)
    {
        void *q = malloc((size_t)(i + 1) * 37);

        if (!q)
        {
            printf("malloc round %d failed\n", i);
            return 1;
        }
        memset(q, i, (size_t)(i + 1) * 37);
        free(q);
    }
    printf("malloc: 16 allocations ok\n");

    /* Thread-local storage (tp) and errno: a failed syscall must set the
     * TLS-based errno, and %m prints it. */
    tls_counter = 41;
    tls_counter++;
    printf("tls: %d\n", tls_counter);

    errno = 0;
    if (open("/no-such-file", O_RDONLY) < 0)
        printf("errno: %d (%m)\n", errno);
    return 0;
}
