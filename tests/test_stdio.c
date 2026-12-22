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

    reset();
    test_printf("%u %u..%u %s %u %s %d\n", 200u, 1u, 1u, "yes",
                4294967295u, "drv_null", -2147483647 - 1);
    expect("driver manifest fields consume the right arguments",
           strcmp(g_capture, "200 1..1 yes 4294967295 drv_null -2147483648\n") == 0);

    reset();
    test_printf("mac %02x:%02x:%02x:%02x:%02x:%02x -> %s\n",
                0x52u, 0x54u, 0u, 1u, 0xabu, 0xffu, "net");
    expect("MAC octets consume their arguments before a string",
           strcmp(g_capture, "mac 52:54:00:01:AB:FF -> net\n") == 0);
    reset();
    test_printf("port %02u %04x:%04x %s %x %02x %03d\n",
                3u, 0x46du, 1u, "USB", 0x42u, 0x123u, -7);
    expect("USB widths, legacy hex, minimum width and sign",
           strcmp(g_capture, "port 03 046D:0001 USB 00000042 123 -07\n") == 0);
    reset();
    test_printf("[%-8s][%8s][%-4d][%4d][%08x][%-8x]\n",
                "ab", "cd", 7, 7, 0x2Au, 0x2Au);
    expect("left/right justification and width",
           strcmp(g_capture,
                  "[ab      ][      cd][7   ][   7]"
                  "[0000002A][2A      ]\n") == 0);
    reset();
    test_printf("[%-5d][%05d]\n", -7, -7);
    expect("sign before zero padding, spaces after a left field",
           strcmp(g_capture, "[-7   ][-0007]\n") == 0);
    reset();
    test_printf("%llx %llu %lld %llx\n",
                0x123456789ABCDEFull, 18446744073709551615ull,
                -9223372036854775807ll - 1, 0ull);
    expect("64-bit length modifiers use no 64-bit division",
           strcmp(g_capture,
                  "0123456789ABCDEF 18446744073709551615 "
                  "-9223372036854775808 0000000000000000\n") == 0);
    reset();
    expect("unknown format stops before a mismatched string",
           test_printf("%q %s\n", 42u, "ignored") < 0 &&
           strcmp(g_capture, "%q %s\n") == 0);
    reset();
    expect("incomplete conversion terminates safely", test_printf("end%") < 0);
    stdio_flush();
    expect("trailing percent is preserved", strcmp(g_capture, "end%") == 0);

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
