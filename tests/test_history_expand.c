// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * tests/test_history_expand.c - host test for history_expand() in the real
 * user/shell/history.c (plan 00 H3): every reference form, word
 * designators, quoting/escaping rules and failed expansions.
 */
#include <stdio.h>
#include <string.h>

#include "history.h"

static int failures;

#define CHECK(cond, what)                                                   \
    do {                                                                    \
        if (!(cond)) {                                                      \
            printf("FAIL line %d: %s\n", __LINE__, what);                   \
            failures++;                                                     \
        }                                                                   \
    } while (0)

static char out[4096];

static void seed(void)
{
    history_clear();
    history_add("echo one two three");
    history_add("ls -l /tmp");
    history_add("make -C src all");
}

static void expect(const char *in, const char *want, int want_changed)
{
    int changed = -1;
    int rc = history_expand(in, out, sizeof(out), &changed);

    if (rc != 0) {
        printf("FAIL: history_expand(\"%s\") = %d, want 0\n", in, rc);
        failures++;
        return;
    }
    if (strcmp(out, want) != 0) {
        printf("FAIL: history_expand(\"%s\") = \"%s\", want \"%s\"\n", in, out,
               want);
        failures++;
    }
    if (changed != want_changed) {
        printf("FAIL: history_expand(\"%s\") changed = %d, want %d\n", in,
               changed, want_changed);
        failures++;
    }
}

static void expect_fail(const char *in)
{
    int changed = -1;

    if (history_expand(in, out, sizeof(out), &changed) != -1) {
        printf("FAIL: history_expand(\"%s\") should fail\n", in);
        failures++;
    }
}

int main(void)
{
    seed();

    /* Event designators. */
    expect("!!", "make -C src all", 1);
    expect("echo !!", "echo make -C src all", 1);
    expect("!1", "echo one two three", 1);
    expect("!2", "ls -l /tmp", 1);
    expect("!3", "make -C src all", 1);
    expect("!-1", "make -C src all", 1);
    expect("!-3", "echo one two three", 1);
    expect("!echo", "echo one two three", 1);
    expect("!?two?", "echo one two three", 1);
    expect("!?two", "!?two", 0); /* unterminated: literal */

    /* Word designators. */
    expect("!$", "all", 1);
    expect("!*", "-C src all", 1);
    expect("!^", "-C", 1);
    expect("echo !$", "echo all", 1);
    expect("echo !*", "echo -C src all", 1);

    /* Quoting and escaping. */
    expect("'!!'", "'!!'", 0);
    expect("\"!!\"", "\"make -C src all\"", 1);
    expect("\"it's !!\"", "\"it's make -C src all\"", 1);
    expect("\\!!", "\\!!", 0);
    expect("! ", "! ", 0);
    expect("!", "!", 0);
    expect("!-", "!-", 0);
    expect("plain words", "plain words", 0);

    /* Bad references execute nothing. */
    expect_fail("!99");
    expect_fail("!0");
    expect_fail("!-0");
    expect_fail("!-99");
    expect_fail("!?nope?");
    expect_fail("!zzz");

    /* The current line is not itself a history entry. */
    CHECK(history_count() == 3, "expansion does not touch the history");

    /* No entries at all. */
    history_clear();
    expect_fail("!!");
    expect_fail("!$");
    expect_fail("!1");

    /* Newest command without arguments. */
    history_add("ls");
    expect("!$", "ls", 1);
    expect("!*", "", 1);
    expect_fail("!^");

    /* Output buffer bound. */
    seed();
    {
        char small[8];
        int changed = -1;

        CHECK(history_expand("!!", small, sizeof(small), &changed) == -1,
              "expansion that does not fit fails");
    }

    history_clear();

    if (failures == 0) {
        printf("test_history_expand: all checks passed\n");
        return 0;
    }
    printf("test_history_expand: %d check(s) failed\n", failures);
    return 1;
}
