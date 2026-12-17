// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * Host test: libc stdio line buffering (compiles the real libc/src/stdio.c).
 *
 * The bug this pins down: putchar_int() used to flush the payload BEFORE
 * storing the newline and then write the newline in a second call, so one
 * line left as two writes (and two printf calls composing a line left as
 * two more).  With several processes writing to the console, another
 * server's text could land between them.
 *
 * stdio.c is compiled with its entry points renamed to test_* and
 * write(2) to test_write (see scripts/run_tests.sh), so the host libc
 * cannot satisfy or inline the calls.  This file declares them itself and
 * keeps the host stdio for its own reporting.  Checks:
 *   - a partial line causes NO write,
 *   - the newline is part of the same write as its line,
 *   - two printf calls composing one line produce ONE write,
 *   - stdio_flush() (called by exit) delivers a partial line.
 */
#include <stdio.h>
#include <string.h>
#include <sys/types.h>

/* The renamed libc/src/stdio.c entry points. */
int test_printf(const char *format, ...);
int test_putchar(int c);
int test_puts(const char *s);
ssize_t test_write(int fd, const void *buf, size_t n);
void stdio_flush(void);

#define CAP_SIZE 1024
static char g_capture[CAP_SIZE];
static size_t g_len;
static int g_writes;

ssize_t test_write(int fd, const void *buf, size_t n)
{
    (void)fd;
    if (g_len + n < sizeof(g_capture)) {
        memcpy(g_capture + g_len, buf, n);
        g_len += n;
        g_capture[g_len] = '\0';
    }
    g_writes++;
    return (ssize_t)n;
}

static int g_fail;

static void expect(const char *what, int cond)
{
    if (cond) {
        fprintf(stderr, "  PASS: %s\n", what);
    } else {
        fprintf(stderr, "  FAIL: %s\n", what);
        g_fail = 1;
    }
}

static void reset(void)
{
    g_len = 0;
    g_writes = 0;
    g_capture[0] = '\0';
}

int main(void)
{
    fprintf(stderr, "stdio line buffering\n");

    reset();
    test_printf("ab");
    expect("partial line is not written yet", g_writes == 0);

    test_printf("cd\n");
    expect("two printf calls make one write", g_writes == 1);
    expect("the newline is in that write",
           g_len == 5 && strcmp(g_capture, "abcd\n") == 0);

    reset();
    test_printf("x\n");
    expect("a short line is one write", g_writes == 1 && g_len == 2 &&
                                             strcmp(g_capture, "x\n") == 0);

    reset();
    test_putchar('y');
    expect("putchar buffers", g_writes == 0);
    stdio_flush();
    expect("stdio_flush delivers the partial line",
           g_writes == 1 && g_len == 1 && g_capture[0] == 'y');

    /* The 256-byte buffer boundary: a full buffer flushes, the rest waits. */
    reset();
    for (int i = 0; i < 300; i++)
        test_putchar('a');
    expect("a full buffer flushes", g_writes == 1 && g_len == 255);
    stdio_flush();
    expect("the remainder is flushed at exit", g_len == 300);

    fprintf(stderr, "stdio line buffering: %s\n", g_fail ? "FAILED" : "PASSED");
    return g_fail ? 1 : 0;
}
