// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <kernel/bootargs.h>

/**
 * Host-side boot argument parser tests (plan 0.10-03 B1).
 *
 * Compiles the real kernel/boot/bootargs.c: bounds (raw length, key and
 * value length, token count), malformed tokens, duplicate keys and values
 * that contain '='.  The console is stubbed so the diagnostics can be
 * checked as text.
 */

static int tests_passed;
static int tests_failed;

#define CHECK(cond, msg)                                 \
    do {                                                 \
        if (cond) {                                      \
            printf("  PASS: %s\n", msg);                  \
            tests_passed++;                              \
        } else {                                         \
            printf("  FAIL: %s\n", msg);                  \
            tests_failed++;                              \
        }                                                \
    } while (0)

/* ---- console stub: keep the diagnostics for inspection ---- */

static char console_log[8192];
static size_t console_used;

static void log_append(const char *s)
{
    while (s && *s && console_used + 1 < sizeof(console_log))
        console_log[console_used++] = *s++;
    console_log[console_used] = '\0';
}

/* Console stubs: the parser's diagnostics land in console_log. */
void console_puts(const char *s)
{
    log_append(s);
}

/* One character of console output (unused by the parser today). */
void console_putc(char c)
{
    char s[2] = { c, '\0' };

    log_append(s);
}

/* Decimal console output: token numbers in the diagnostics. */
void console_putdec(uint32_t value)
{
    char buf[16];

    snprintf(buf, sizeof(buf), "%u", value);
    log_append(buf);
}

static void log_reset(void)
{
    console_used = 0;
    console_log[0] = '\0';
}

/* ---- helpers ---- */

static void test_empty(void)
{
    bootargs_t args;

    printf("empty input\n");
    bootargs_parse(&args, NULL, 0);
    CHECK(args.count == 0, "NULL raw gives an empty table");
    bootargs_parse(&args, "   \t  ", 6);
    CHECK(args.count == 0, "separators only give an empty table");
    bootargs_parse(&args, "", 0);
    CHECK(args.count == 0, "zero length gives an empty table");
}

static void test_basic(void)
{
    bootargs_t args;
    const char raw[] = "root=ramfs\tusr=UUID=ABCD-1234  quiet";

    printf("basic tokens\n");
    const size_t n = bootargs_parse(&args, raw, sizeof(raw) - 1);
    CHECK(n == 3 && args.count == 3, "three tokens accepted");
    CHECK(strcmp(args.entries[0].key, "root") == 0 &&
          args.entries[0].has_value &&
          strcmp(args.entries[0].value, "ramfs") == 0,
          "root=ramfs");
    CHECK(strcmp(args.entries[1].key, "usr") == 0 &&
          strcmp(args.entries[1].value, "UUID=ABCD-1234") == 0,
          "the first '=' splits: usr value keeps UUID=");
    CHECK(strcmp(args.entries[2].key, "quiet") == 0 &&
          !args.entries[2].has_value && args.entries[2].value[0] == '\0',
          "bare key has no value");
}

static void test_empty_value(void)
{
    bootargs_t args;

    printf("empty value\n");
    bootargs_parse(&args, "root=", 5);
    CHECK(args.count == 1 && args.entries[0].has_value &&
          strcmp(args.entries[0].key, "root") == 0 &&
          args.entries[0].value[0] == '\0',
          "root= is an entry with an empty value");
}

static void test_lengths(void)
{
    char raw[BOOTARGS_RAW_MAX + 32];
    bootargs_t args;
    char key[BOOTARGS_KEY_MAX + 3];

    printf("length bounds\n");

    memset(key, 'k', sizeof(key) - 1);
    key[sizeof(key) - 1] = '\0';

    snprintf(raw, sizeof(raw), "%s=v", key); /* 33-char key */
    log_reset();
    bootargs_parse(&args, raw, strlen(raw));
    CHECK(args.count == 0, "33-character key rejected");
    CHECK(strstr(console_log, "rejected token #1 (key too long)") != NULL,
          "key-too-long diagnostic");

    key[BOOTARGS_KEY_MAX] = '\0'; /* exactly 32 */
    snprintf(raw, sizeof(raw), "%s=v", key);
    bootargs_parse(&args, raw, strlen(raw));
    CHECK(args.count == 1, "32-character key accepted");

    /* Value of exactly 255 bytes, then 256. */
    char value[BOOTARGS_VALUE_MAX + 2];

    memset(value, 'v', sizeof(value) - 1);
    value[sizeof(value) - 1] = '\0';

    snprintf(raw, sizeof(raw), "k=%s", value + 1); /* 255 */
    bootargs_parse(&args, raw, strlen(raw));
    CHECK(args.count == 1 &&
          strlen(args.entries[0].value) == BOOTARGS_VALUE_MAX,
          "255-byte value accepted");

    snprintf(raw, sizeof(raw), "k=%s", value); /* 256 */
    log_reset();
    bootargs_parse(&args, raw, strlen(raw));
    CHECK(args.count == 0, "256-byte value rejected");
    CHECK(strstr(console_log, "rejected token #1 (value too long)") != NULL,
          "value-too-long diagnostic");
}

static void test_bad_tokens(void)
{
    bootargs_t args;
    const char raw[] = "=x ROOT=1 root/usr=2 a=b\x7f ok=1";

    printf("malformed tokens\n");
    log_reset();
    bootargs_parse(&args, raw, sizeof(raw) - 1);
    CHECK(args.count == 1 &&
          strcmp(args.entries[0].key, "ok") == 0,
          "only the valid token survives");
    CHECK(strstr(console_log, "rejected token #1 (empty key)") != NULL,
          "empty key diagnostic");
    CHECK(strstr(console_log,
                 "rejected token #2 (invalid key character)") != NULL,
          "uppercase key rejected");
    CHECK(strstr(console_log,
                 "rejected token #3 (invalid key character)") != NULL,
          "'/' in key rejected");
    CHECK(strstr(console_log,
                 "rejected token #4 (invalid value character)") != NULL,
          "DEL in value rejected");
}

static void test_too_many(void)
{
    char raw[BOOTARGS_MAX_TOKENS * 8];
    bootargs_t args;
    size_t used = 0;

    printf("token count bound\n");
    for (unsigned i = 0; i < BOOTARGS_MAX_TOKENS + 1; i++)
        used += (size_t)snprintf(raw + used, sizeof(raw) - used, "k%u=v ", i);

    log_reset();
    bootargs_parse(&args, raw, used);
    CHECK(args.count == BOOTARGS_MAX_TOKENS, "only 32 tokens kept");
    CHECK(strstr(console_log, "rejected token #33 (too many tokens)") != NULL,
          "33rd token rejected and logged");
}

static void test_duplicates(void)
{
    bootargs_t args;
    const char raw[] = "root=ramfs a=1 root=UUID=AA-BB a=2";

    printf("duplicate keys\n");
    log_reset();
    bootargs_parse(&args, raw, sizeof(raw) - 1);
    CHECK(args.count == 2, "duplicates collapse into two entries");
    CHECK(strcmp(args.entries[0].key, "root") == 0 &&
          strcmp(args.entries[0].value, "UUID=AA-BB") == 0,
          "last root value wins at the first position");
    CHECK(strcmp(args.entries[1].key, "a") == 0 &&
          strcmp(args.entries[1].value, "2") == 0,
          "last a value wins");
    CHECK(strstr(console_log, "duplicate key 'root'") != NULL &&
          strstr(console_log, "duplicate key 'a'") != NULL,
          "both duplicates logged");
}

static void test_truncation(void)
{
    char raw[BOOTARGS_RAW_MAX + 64];
    bootargs_t args;
    size_t used = 0;

    printf("raw length bound\n");
    /*
     * Fill with "aaaa=bbbb " tokens; the byte at BOOTARGS_RAW_MAX lands in
     * the middle of a token that must be dropped whole.
     */
    while (used + 10 <= sizeof(raw))
    {
        memcpy(raw + used, "aaaa=bbbb ", 10);
        used += 10;
    }

    log_reset();
    bootargs_parse(&args, raw, used);
    CHECK(args.count > 0, "tokens before the limit survive");
    CHECK(strstr(console_log, "truncated at a token boundary") != NULL,
          "truncation logged");

    bool all_full = true;
    for (size_t i = 0; i < args.count; i++)
    {
        if (strcmp(args.entries[i].key, "aaaa") != 0 ||
            strcmp(args.entries[i].value, "bbbb") != 0)
            all_full = false;
    }
    CHECK(all_full, "no partial token was kept");

    /* Exactly at the limit: no truncation diagnostic. */
    log_reset();
    bootargs_parse(&args, raw, BOOTARGS_RAW_MAX);
    CHECK(strstr(console_log, "truncated") == NULL,
          "a command line of exactly 1024 bytes is not truncated");
}

static void test_find(void)
{
    bootargs_t args;
    const char raw[] = "root=ramfs quiet";

    printf("lookup\n");
    bootargs_parse(&args, raw, sizeof(raw) - 1);
    CHECK(bootargs_find(&args, "root") != NULL &&
          strcmp(bootargs_find(&args, "root")->value, "ramfs") == 0,
          "find root");
    CHECK(bootargs_find(&args, "quiet") != NULL &&
          !bootargs_find(&args, "quiet")->has_value,
          "find bare key");
    CHECK(bootargs_find(&args, "missing") == NULL, "missing key is NULL");
    CHECK(bootargs_find(NULL, "root") == NULL, "NULL table is NULL");
}

static void test_argv(void)
{
    bootargs_t args;
    char storage[BOOTARGS_ARGV_MAX];
    char *argv[BOOTARGS_MAX_TOKENS + 2];
    const char raw[] = "root=ramfs quiet empty= a=b=c";

    printf("argv construction\n");
    bootargs_parse(&args, raw, sizeof(raw) - 1);

    int argc = bootargs_build_argv(&args, "/init", storage, sizeof(storage),
                                   argv, (int)(sizeof(argv) / sizeof(argv[0])));
    CHECK(argc == 5, "argv0 plus four entries");
    CHECK(strcmp(argv[0], "/init") == 0, "argv[0] is the init path");
    CHECK(strcmp(argv[1], "root=ramfs") == 0, "argv[1]");
    CHECK(strcmp(argv[2], "quiet") == 0, "bare key stays bare");
    CHECK(strcmp(argv[3], "empty=") == 0, "empty value keeps the '='");
    CHECK(strcmp(argv[4], "a=b=c") == 0, "value keeps later '='");
    CHECK(argv[5] == NULL, "argv is NULL-terminated");

    CHECK(bootargs_build_argv(&args, "/init", storage, 8, argv,
                              (int)(sizeof(argv) / sizeof(argv[0]))) < 0,
          "small storage fails instead of truncating");
    CHECK(bootargs_build_argv(&args, "/init", storage, sizeof(storage),
                              argv, 4) < 0,
          "small vector fails instead of truncating");
    CHECK(bootargs_build_argv(NULL, "/init", storage, sizeof(storage), argv,
                              (int)(sizeof(argv) / sizeof(argv[0]))) < 0,
          "NULL table fails");
}

/* Run every case; a failure makes the process exit non-zero. */
int main(void)
{
    test_empty();
    test_basic();
    test_empty_value();
    test_lengths();
    test_bad_tokens();
    test_too_many();
    test_duplicates();
    test_truncation();
    test_find();
    test_argv();

    printf("\nbootargs tests: %d passed, %d failed\n", tests_passed,
           tests_failed);
    return tests_failed ? 1 : 0;
}
