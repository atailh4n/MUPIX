// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * Host test: process comm names (kernel/include/kernel/process.h).
 *
 * process_comm_from_path() is pure: it stores the executable basename in
 * the 16-byte comm field, truncated and NUL-terminated.  ps prints it.
 */
#include <stdio.h>
#include <string.h>

#include <kernel/process.h>

static int failures;
static int checks;

static void check_str(const char *what, const char *got, const char *want)
{
    checks++;
    if (strcmp(got, want) == 0)
    {
        printf("  PASS: %s (\"%s\")\n", what, got);
    }
    else
    {
        printf("  FAIL: %s: got \"%s\", want \"%s\"\n", what, got, want);
        failures++;
    }
}

int main(void)
{
    char comm[PROCESS_COMM_LEN];

    printf("comm names\n");
    printf("----------\n");

    process_comm_from_path(comm, "shell");
    check_str("bare name", comm, "shell");

    process_comm_from_path(comm, "/shell");
    check_str("absolute path", comm, "shell");

    process_comm_from_path(comm, "/disk/bin/blksrv");
    check_str("nested path", comm, "blksrv");

    process_comm_from_path(comm, "consrv");
    check_str("server name", comm, "consrv");

    /* 15 bytes max plus the NUL: the tail is dropped, the head kept. */
    process_comm_from_path(comm, "/a-very-long-program-name");
    check_str("truncated", comm, "a-very-long-pro");
    checks++;
    if (strlen(comm) == PROCESS_COMM_LEN - 1)
        printf("  PASS: truncated to %d bytes\n", PROCESS_COMM_LEN - 1);
    else
    {
        printf("  FAIL: truncated length %d\n", (int)strlen(comm));
        failures++;
    }

    process_comm_from_path(comm, NULL);
    check_str("NULL path is empty", comm, "");

    process_comm_from_path(comm, "");
    check_str("empty path is empty", comm, "");

    process_comm_from_path(NULL, "shell"); /* must not crash */
    checks++;
    printf("  PASS: NULL comm is ignored\n");

    printf("----------\n");
    printf("%d checks, %d failure(s)\n", checks, failures);
    return failures ? 1 : 0;
}
