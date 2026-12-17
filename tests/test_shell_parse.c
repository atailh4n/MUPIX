// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * tests/test_shell_parse.c - host test for the real user/shell/parse.c.
 *
 * Compiles the shell parser unchanged and drives it with stub expansion
 * callbacks, so this is a real-code suite (see tests/README.md).
 */
#include <stdio.h>
#include <string.h>

#include "parse.h"

static int failures;

#define CHECK(cond, what)                                                   \
    do {                                                                    \
        if (!(cond)) {                                                      \
            printf("FAIL line %d: %s\n", __LINE__, what);                   \
            failures++;                                                     \
        }                                                                   \
    } while (0)

/* FOO -> hello, BAR -> "", ? -> 7, anything else -> empty. */
static int stub_var(void *ctx, const char *name, size_t nlen,
                    char *out, size_t cap)
{
    const char *value = "";
    size_t len;

    (void)ctx;
    if (nlen == 1 && name[0] == '?')
        value = "7";
    else if (nlen == 3 && memcmp(name, "FOO", 3) == 0)
        value = "hello";
    else if (nlen == 3 && memcmp(name, "BAR", 3) == 0)
        value = "";

    len = strlen(value);
    if (len > cap)
        len = cap;
    memcpy(out, value, len);
    return (int)len;
}

/* $(anything) -> "<anything>". */
static int stub_cmdsub(void *ctx, const char *cmd, size_t clen,
                       char *out, size_t cap)
{
    size_t n = 0;

    (void)ctx;
    if (cap < clen + 2)
        return -1;
    out[n++] = '<';
    for (size_t i = 0; i < clen; i++)
        out[n++] = cmd[i];
    out[n++] = '>';
    return (int)n;
}

static int parse_ok(sh_parse *p, const char *line)
{
    static sh_expand ex;
    ex.ctx = 0;
    ex.var = stub_var;
    ex.cmdsub = stub_cmdsub;
    return sh_parse_line(p, line, &ex);
}

static int word_is(sh_parse *p, int idx, const char *want)
{
    return p->tok[idx].kind == SH_TOK_WORD &&
           strcmp(sh_token_text(p, &p->tok[idx]), want) == 0;
}

static void test_plain(void)
{
    static sh_parse p;

    CHECK(parse_ok(&p, "echo hello") == 0, "plain parse");
    CHECK(p.ntoks == 2, "plain token count");
    CHECK(word_is(&p, 0, "echo"), "plain word 0");
    CHECK(word_is(&p, 1, "hello"), "plain word 1");
}

static void test_spaces(void)
{
    static sh_parse p;

    CHECK(parse_ok(&p, "   echo    hi   ") == 0, "spaces parse");
    CHECK(p.ntoks == 2, "spaces token count");
    CHECK(word_is(&p, 0, "echo") && word_is(&p, 1, "hi"), "spaces words");
}

static void test_operators(void)
{
    static sh_parse p;

    CHECK(parse_ok(&p, "a | b > c >> d < e && f || g ; h") == 0, "ops parse");
    CHECK(p.ntoks == 15, "ops token count");
    CHECK(p.tok[1].kind == SH_TOK_PIPE, "pipe");
    CHECK(p.tok[3].kind == SH_TOK_GT, "gt");
    CHECK(p.tok[5].kind == SH_TOK_GTGT, "gtgt");
    CHECK(p.tok[7].kind == SH_TOK_LT, "lt");
    CHECK(p.tok[9].kind == SH_TOK_AND, "and");
    CHECK(p.tok[11].kind == SH_TOK_OR, "or");
    CHECK(p.tok[13].kind == SH_TOK_SEMI, "semi");
}

static void test_quotes(void)
{
    static sh_parse p;

    CHECK(parse_ok(&p, "echo 'a b' \"c d\"") == 0, "quotes parse");
    CHECK(p.ntoks == 3, "quotes token count");
    CHECK(word_is(&p, 1, "a b"), "single quotes keep space");
    CHECK(word_is(&p, 2, "c d"), "double quotes keep space");

    CHECK(parse_ok(&p, "echo \"$FOO\" '$FOO'") == 0, "quote expansion parse");
    CHECK(word_is(&p, 1, "hello"), "double quotes expand");
    CHECK(word_is(&p, 2, "$FOO"), "single quotes do not expand");
}

static void test_escapes(void)
{
    static sh_parse p;

    CHECK(parse_ok(&p, "echo a\\ b \\$FOO \"a\\\"b\"") == 0, "escape parse");
    CHECK(p.ntoks == 4, "escape token count");
    CHECK(word_is(&p, 1, "a b"), "escaped space");
    CHECK(word_is(&p, 2, "$FOO"), "escaped dollar");
    CHECK(word_is(&p, 3, "a\"b"), "escaped quote in double quotes");
}

static void test_empty_words(void)
{
    static sh_parse p;

    CHECK(parse_ok(&p, "echo \"\" ''") == 0, "empty word parse");
    CHECK(p.ntoks == 3, "empty word token count");
    CHECK(word_is(&p, 1, ""), "empty double-quoted word");
    CHECK(word_is(&p, 2, ""), "empty single-quoted word");
}

static void test_expansion(void)
{
    static sh_parse p;

    CHECK(parse_ok(&p, "echo $FOO $BAR $? ${FOO}x") == 0, "expansion parse");
    CHECK(p.ntoks == 5, "expansion token count");
    CHECK(word_is(&p, 1, "hello"), "$FOO");
    CHECK(word_is(&p, 2, ""), "$BAR is empty but still a word");
    CHECK(word_is(&p, 3, "7"), "$?");
    CHECK(word_is(&p, 4, "hellox"), "${FOO}x");

    CHECK(parse_ok(&p, "echo $(echo hi)") == 0, "cmdsub parse");
    CHECK(p.ntoks == 2, "cmdsub token count");
    CHECK(word_is(&p, 1, "<echo hi>"), "cmdsub content");
}

static void test_errors(void)
{
    static sh_parse p;

    CHECK(parse_ok(&p, "echo 'unterminated") == -1, "unterminated single quote");
    CHECK(p.error != NULL, "unterminated quote sets an error");
    CHECK(parse_ok(&p, "echo \"unterminated") == -1, "unterminated double quote");
    CHECK(parse_ok(&p, "echo $(unterminated") == -1, "unterminated cmdsub");
    CHECK(parse_ok(&p, "echo hi &") == -1, "single ampersand rejected");
}

static void test_long_line(void)
{
    static sh_parse p;
    static char line[1025];

    memcpy(line, "echo ", 5);
    memset(line + 5, 'a', 1018);
    line[1023] = '\0';

    CHECK(parse_ok(&p, line) == 0, "1024-byte line parses");
    CHECK(p.ntoks == 2, "1024-byte line token count");
    CHECK(p.tok[1].len == 1018, "1024-byte line word length");
}

static void test_too_many_tokens(void)
{
    static sh_parse p;
    static char line[401];

    for (int i = 0; i < 200; i++) {
        line[i * 2] = 'a';
        line[i * 2 + 1] = ' ';
    }
    line[400] = '\0';

    CHECK(parse_ok(&p, line) == -1, "too many tokens rejected");
    CHECK(p.error != NULL, "too many tokens sets an error");
}

int main(void)
{
    test_plain();
    test_spaces();
    test_operators();
    test_quotes();
    test_escapes();
    test_empty_words();
    test_expansion();
    test_errors();
    test_long_line();
    test_too_many_tokens();

    if (failures) {
        printf("test_shell_parse: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_shell_parse: all checks passed\n");
    return 0;
}
