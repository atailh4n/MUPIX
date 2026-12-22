// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/*
 * argvtest - PID 1 boot argument delivery test (plan 0.10-03 B2/B3).
 *
 * ARGVTEST_CMDLINE is the command line the boot loader received: the
 * build passes the same string to QEMU -append (i386/riscv64) or to the
 * GRUB multiboot2 line (amd64).  The kernel parser validates it and
 * delivers it to PID 1 as argv, so as PID 1 this test derives the
 * expected vector from the raw string and diffs it.
 *
 * The vector is kept free of duplicates and malformed tokens: the parser
 * contract itself is covered by the host test_bootargs.  What this test
 * proves is the end-to-end delivery: raw command line -> architecture
 * binding -> parser -> PID 1 argv on the user stack, with an empty envp.
 *
 * Run as an ordinary child it checks the opposite direction: the boot
 * arguments were not inherited (they exist only in PID 1's argv).
 */

#ifndef ARGVTEST_CMDLINE
#define ARGVTEST_CMDLINE ""
#endif

#define ARGVTEST_MAX_TOKENS 32

static int has_char(const char *s, char c)
{
    for (; *s; s++)
        if (*s == c)
            return 1;
    return 0;
}

/* Split @raw on space/tab into @tok (strings packed in @buf). Returns the
 * token count, or -1 when the vector or the buffer is too small. */
static int split(const char *raw, char *buf, size_t cap, char *tok[], int max)
{
    size_t used = 0;
    int count = 0;

    while (*raw)
    {
        while (*raw == ' ' || *raw == '\t')
            raw++;
        if (!*raw)
            break;
        if (count >= max)
            return -1;

        const char *start = raw;
        while (*raw && *raw != ' ' && *raw != '\t')
            raw++;

        const size_t len = (size_t)(raw - start);
        if (used + len + 1 > cap)
            return -1;
        memcpy(buf + used, start, len);
        buf[used + len] = '\0';
        tok[count++] = buf + used;
        used += len + 1;
    }
    return count;
}

/* Dump argv/envp, then diff as PID 1 or check for leaks as a child. */
int main(int argc, char **argv, char **envp)
{
    printf("argvtest: argc=%d\n", argc);
    for (int i = 0; i < argc; i++)
        printf("argvtest: argv[%d]=%s\n", i, argv[i]);
    for (int i = 0; envp && envp[i]; i++)
        printf("argvtest: envp[%d]=%s\n", i, envp[i]);

    int rc = 0;

    if (envp && envp[0])
    {
        printf("argvtest: envp is not empty\n");
        rc = 1;
    }

    if (getpid() != 1)
    {
        /* Boot arguments belong to PID 1 only: none may appear here. */
        int leak = 0;

        for (int i = 1; i < argc; i++)
            if (has_char(argv[i], '='))
                leak = 1;
        printf("argvtest: child %s\n", leak ? "BOOT-ARG LEAK" : "argv clean");
        return leak ? 1 : rc;
    }

    static char expected_buf[2048];
    static char *expected[ARGVTEST_MAX_TOKENS + 2];

    expected[0] = "/init";
    const int tokens = split(ARGVTEST_CMDLINE, expected_buf,
                             sizeof(expected_buf), expected + 1,
                             ARGVTEST_MAX_TOKENS);

    if (tokens < 0)
    {
        printf("argvtest: cannot split the expected command line\n");
        rc = 1;
    }
    else
    {
        const int expected_argc = tokens + 1;

        if (argc != expected_argc)
        {
            printf("argvtest: argc %d, expected %d\n", argc, expected_argc);
            rc = 1;
        }
        else
        {
            for (int i = 0; i < argc; i++)
            {
                if (strcmp(argv[i], expected[i]) != 0)
                {
                    printf("argvtest: argv[%d]=%s, expected %s\n", i, argv[i],
                           expected[i]);
                    rc = 1;
                }
            }
        }
    }

    printf("argvtest: RESULT: %s\n", rc ? "FAIL" : "PASS");

    /*
     * Stay alive as PID 1: the boot test reads the result above and ends
     * the VM itself.
     */
    for (;;)
        sleep(100);
}
