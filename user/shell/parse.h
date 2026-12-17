/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/shell/parse.h - a small, pure shell parser.
 *
 * The parser turns one input line into a flat token stream: words and the
 * operators | > >> < && || ;.  It performs quote removal, backslash
 * escapes and $-expansion, but it owns no state: expansion is delegated to
 * two callbacks supplied by the caller (the executor in the shell, stubs
 * in the host test).  Command substitution $(...) is *identified* here and
 * handed to the cmdsub callback as raw text.
 *
 * No libc beyond <stddef.h> is used, so the same source compiles for the
 * freestanding userland and for the host test.
 */
#ifndef SH_PARSE_H
#define SH_PARSE_H

#include <stddef.h>

#define SH_MAX_TOKENS 128
#define SH_POOL_CAP   8192
#define SH_WORD_CAP   1024

typedef enum {
    SH_TOK_WORD,
    SH_TOK_PIPE,   /* |  */
    SH_TOK_GT,     /* >  */
    SH_TOK_GTGT,   /* >> */
    SH_TOK_LT,     /* <  */
    SH_TOK_AND,    /* && */
    SH_TOK_OR,     /* || */
    SH_TOK_SEMI    /* ;  */
} sh_tok_kind;

typedef struct {
    sh_tok_kind kind;
    int off; /* word text offset in the parse pool */
    int len;
} sh_token;

/*
 * Expand $NAME (name may be "?" for the last status, or the inside of
 * ${...}).  Write at most cap bytes to out and return the byte count, or
 * -1 on error.
 */
typedef int (*sh_var_expand_fn)(void *ctx, const char *name, size_t nlen,
                                char *out, size_t cap);

/*
 * Run the command text inside $(...) and write its output to out (at most
 * cap bytes).  Return the byte count, or -1 on error.
 */
typedef int (*sh_cmd_subst_fn)(void *ctx, const char *cmd, size_t clen,
                               char *out, size_t cap);

typedef struct {
    void *ctx;
    sh_var_expand_fn var;
    sh_cmd_subst_fn cmdsub;
} sh_expand;

typedef struct {
    sh_token tok[SH_MAX_TOKENS];
    int ntoks;
    char pool[SH_POOL_CAP];
    int pool_len;
    const char *error; /* NULL on success, else a static message */
} sh_parse;

/* Returns 0 on success, -1 on a parse error (p->error is set). */
int sh_parse_line(sh_parse *p, const char *line, const sh_expand *ex);

/* NUL-terminated text of a WORD token (never NULL). */
const char *sh_token_text(const sh_parse *p, const sh_token *t);

#endif /* SH_PARSE_H */
