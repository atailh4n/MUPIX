// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/shell/parse.c - lexer/parser for the MUPIX shell (see parse.h).
 *
 * Grammar (the executor gives it structure):
 *
 *   list     := andor ( ';' andor )*
 *   andor    := pipeline ( ( '&&' | '||' ) pipeline )*
 *   pipeline := command ( '|' command )*
 *   command  := ( word | redirection )+
 *   redirection := ( '>' | '>>' | '<' ) word
 *
 * This file only produces the token stream; it is deliberately pure so
 * tests/test_shell_parse.c can compile it on the host.
 */
#include "parse.h"

static int is_space(char c)
{
    return c == ' ' || c == '\t';
}

static int is_digit(char c)
{
    return c >= '0' && c <= '9';
}

static int is_alpha(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static int is_name_char(char c)
{
    return is_alpha(c) || is_digit(c);
}

static int tok_add(sh_parse *p, sh_tok_kind kind, int off, int len)
{
    if (p->ntoks >= SH_MAX_TOKENS) {
        p->error = "too many tokens";
        return -1;
    }
    p->tok[p->ntoks].kind = kind;
    p->tok[p->ntoks].off = off;
    p->tok[p->ntoks].len = len;
    p->ntoks++;
    return 0;
}

static int word_add(sh_parse *p, const char *w, int len)
{
    int off;

    if (len < 0)
        len = 0;
    if (p->pool_len + len + 1 > SH_POOL_CAP) {
        p->error = "word too long";
        return -1;
    }

    off = p->pool_len;
    for (int i = 0; i < len; i++)
        p->pool[p->pool_len++] = w[i];
    p->pool[p->pool_len++] = '\0';

    return tok_add(p, SH_TOK_WORD, off, len);
}

const char *sh_token_text(const sh_parse *p, const sh_token *t)
{
    if (!t || t->kind != SH_TOK_WORD)
        return "";
    if (t->off < 0 || t->off >= p->pool_len)
        return "";
    return &p->pool[t->off];
}

/*
 * Find the ')' matching a "$(" whose '(' is at line[open].  Quotes and
 * escapes are skipped, and nested "$(" increments the depth.  Returns the
 * index of the closing ')' or -1.
 */
static int scan_cmdsub(const char *line, int open)
{
    int depth = 1;
    int i = open + 1;

    while (line[i]) {
        char c = line[i];

        if (c == '\\' && line[i + 1]) {
            i += 2;
            continue;
        }
        if (c == '\'') {
            i++;
            while (line[i] && line[i] != '\'')
                i++;
            if (line[i] == '\'')
                i++;
            continue;
        }
        if (c == '"') {
            i++;
            while (line[i] && line[i] != '"') {
                if (line[i] == '\\' && line[i + 1])
                    i += 2;
                else
                    i++;
            }
            if (line[i] == '"')
                i++;
            continue;
        }
        if (c == '$' && line[i + 1] == '(') {
            depth++;
            i += 2;
            continue;
        }
        if (c == ')') {
            depth--;
            if (depth == 0)
                return i;
        }
        i++;
    }
    return -1;
}

/* Append n bytes to the current word, bounded by SH_WORD_CAP. */
static int word_append(sh_parse *p, char *wbuf, int *wl, const char *s, int n)
{
    if (n < 0)
        n = 0;
    if (*wl + n > SH_WORD_CAP) {
        p->error = "word too long";
        return -1;
    }
    for (int i = 0; i < n; i++)
        wbuf[(*wl)++] = s[i];
    return 0;
}

/*
 * Expand one "$..." at line[*i].  On return *i points past what was
 * consumed.  Appends the expansion to wbuf.
 */
static int expand_at(sh_parse *p, const char *line, int *i,
                     char *wbuf, int *wl, const sh_expand *ex)
{
    int at = *i;

    if (line[at + 1] == '(') {
        int close = scan_cmdsub(line, at + 1);

        if (close < 0) {
            p->error = "unterminated $(";
            return -1;
        }
        if (ex && ex->cmdsub) {
            const int n = ex->cmdsub(ex->ctx, &line[at + 2],
                                    (size_t)(close - (at + 2)),
                                    wbuf + *wl, (size_t)(SH_WORD_CAP - *wl));
            if (n < 0) {
                p->error = "command substitution failed";
                return -1;
            }
            if (word_append(p, wbuf, wl, wbuf + *wl, n) < 0)
                return -1;
        }
        *i = close + 1;
        return 0;
    }

    if (line[at + 1] == '{') {
        int j = at + 2;

        while (line[j] && line[j] != '}')
            j++;
        if (!line[j]) {
            p->error = "unterminated ${";
            return -1;
        }
        if (ex && ex->var) {
            const int n = ex->var(ex->ctx, &line[at + 2],
                                  (size_t)(j - (at + 2)),
                                  wbuf + *wl, (size_t)(SH_WORD_CAP - *wl));
            if (n < 0) {
                p->error = "expansion failed";
                return -1;
            }
            if (word_append(p, wbuf, wl, wbuf + *wl, n) < 0)
                return -1;
        }
        *i = j + 1;
        return 0;
    }

    if (line[at + 1] == '?') {
        if (ex && ex->var) {
            const int n = ex->var(ex->ctx, "?", 1, wbuf + *wl,
                                  (size_t)(SH_WORD_CAP - *wl));
            if (n < 0) {
                p->error = "expansion failed";
                return -1;
            }
            if (word_append(p, wbuf, wl, wbuf + *wl, n) < 0)
                return -1;
        }
        *i = at + 2;
        return 0;
    }

    if (is_alpha(line[at + 1])) {
        int j = at + 2;

        while (is_name_char(line[j]))
            j++;
        if (ex && ex->var) {
            const int n = ex->var(ex->ctx, &line[at + 1],
                                  (size_t)(j - (at + 1)),
                                  wbuf + *wl, (size_t)(SH_WORD_CAP - *wl));
            if (n < 0) {
                p->error = "expansion failed";
                return -1;
            }
            if (word_append(p, wbuf, wl, wbuf + *wl, n) < 0)
                return -1;
        }
        *i = j;
        return 0;
    }

    /* A lone '$' is literal. */
    if (word_append(p, wbuf, wl, "$", 1) < 0)
        return -1;
    *i = at + 1;
    return 0;
}

int sh_parse_line(sh_parse *p, const char *line, const sh_expand *ex)
{
    int i = 0;

    p->ntoks = 0;
    p->pool_len = 0;
    p->error = 0;

    while (line[i]) {
        char c = line[i];

        if (is_space(c)) {
            i++;
            continue;
        }

        if (c == '|') {
            if (line[i + 1] == '|') {
                if (tok_add(p, SH_TOK_OR, 0, 0) < 0)
                    return -1;
                i += 2;
            } else {
                if (tok_add(p, SH_TOK_PIPE, 0, 0) < 0)
                    return -1;
                i++;
            }
            continue;
        }
        if (c == '&') {
            if (line[i + 1] == '&') {
                if (tok_add(p, SH_TOK_AND, 0, 0) < 0)
                    return -1;
                i += 2;
                continue;
            }
            p->error = "unexpected '&'";
            return -1;
        }
        if (c == ';') {
            if (tok_add(p, SH_TOK_SEMI, 0, 0) < 0)
                return -1;
            i++;
            continue;
        }
        if (c == '>') {
            if (line[i + 1] == '>') {
                if (tok_add(p, SH_TOK_GTGT, 0, 0) < 0)
                    return -1;
                i += 2;
            } else {
                if (tok_add(p, SH_TOK_GT, 0, 0) < 0)
                    return -1;
                i++;
            }
            continue;
        }
        if (c == '<') {
            if (tok_add(p, SH_TOK_LT, 0, 0) < 0)
                return -1;
            i++;
            continue;
        }

        /* A word. */
        {
            char wbuf[SH_WORD_CAP];
            int wl = 0;
            int started = 0;

            while (line[i]) {
                c = line[i];

                if (is_space(c) || c == '|' || c == '&' || c == ';' ||
                    c == '>' || c == '<')
                    break;

                started = 1;

                if (c == '\'') {
                    i++;
                    while (line[i] && line[i] != '\'') {
                        if (word_append(p, wbuf, &wl, &line[i], 1) < 0)
                            return -1;
                        i++;
                    }
                    if (line[i] != '\'') {
                        p->error = "unterminated quote";
                        return -1;
                    }
                    i++;
                    continue;
                }
                if (c == '"') {
                    i++;
                    while (line[i] && line[i] != '"') {
                        c = line[i];
                        if (c == '\\' && line[i + 1] &&
                            (line[i + 1] == '$' || line[i + 1] == '"' ||
                             line[i + 1] == '\\')) {
                            if (word_append(p, wbuf, &wl, &line[i + 1], 1) < 0)
                                return -1;
                            i += 2;
                        } else if (c == '$') {
                            if (expand_at(p, line, &i, wbuf, &wl, ex) < 0)
                                return -1;
                        } else {
                            if (word_append(p, wbuf, &wl, &line[i], 1) < 0)
                                return -1;
                            i++;
                        }
                    }
                    if (line[i] != '"') {
                        p->error = "unterminated quote";
                        return -1;
                    }
                    i++;
                    continue;
                }
                if (c == '\\') {
                    i++;
                    if (line[i]) {
                        if (word_append(p, wbuf, &wl, &line[i], 1) < 0)
                            return -1;
                        i++;
                    }
                    continue;
                }
                if (c == '$') {
                    if (expand_at(p, line, &i, wbuf, &wl, ex) < 0)
                        return -1;
                    continue;
                }

                if (word_append(p, wbuf, &wl, &line[i], 1) < 0)
                    return -1;
                i++;
            }

            if (started && word_add(p, wbuf, wl) < 0)
                return -1;
        }
    }

    return 0;
}
