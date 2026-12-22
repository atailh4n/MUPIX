// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_BOOTARGS_H
#define KERNEL_BOOTARGS_H

#include <stdbool.h>
#include <stddef.h>

/*
 * Boot argument table (plan 0.10-03 §3.1).
 *
 * The architecture entry hands the raw bootloader command line to
 * kernel_main(), which parses it once into this fixed-size table and
 * delivers it to PID 1 as argv.  The kernel never interprets a key: it
 * only validates the shape and preserves the order, so an unknown key is
 * still passed on (and grants nothing).
 *
 * Grammar:
 *   - separators are space and tab;
 *   - a token is "key" or "key=value";
 *   - key:   [a-z0-9_.-], 1..BOOTARGS_KEY_MAX characters;
 *   - value: printable ASCII 0x21..0x7e, 0..BOOTARGS_VALUE_MAX characters;
 *     the first '=' splits, so "root=UUID=ABCD-1234" has the value
 *     "UUID=ABCD-1234".
 *
 * A malformed token is dropped on its own (and logged); parsing continues
 * with the next token.  At most BOOTARGS_MAX_TOKENS entries are kept.
 * When a key repeats, the last value wins: the entry keeps the position
 * of its first occurrence and is logged.  A raw command line longer than
 * BOOTARGS_RAW_MAX bytes is cut at a token boundary (also logged).
 */

#define BOOTARGS_RAW_MAX    1024u
#define BOOTARGS_MAX_TOKENS 32u
#define BOOTARGS_KEY_MAX    32u
#define BOOTARGS_VALUE_MAX  255u

/*
 * Room for the text of PID 1's argv: the accepted tokens are at most the
 * raw 1024 bytes plus one NUL per token (32), well below this bound.
 */
#define BOOTARGS_ARGV_MAX   2048u

typedef struct bootargs_entry
{
    char key[BOOTARGS_KEY_MAX + 1];
    char value[BOOTARGS_VALUE_MAX + 1];
    bool has_value; /* false for a bare "key" token */
} bootargs_entry_t;

typedef struct bootargs
{
    size_t count;
    bootargs_entry_t entries[BOOTARGS_MAX_TOKENS];
} bootargs_t;

/* Empty the table. */
void bootargs_reset(bootargs_t *args);

/*
 * Parse @len bytes of @raw (NUL termination is not required) into @args,
 * which is reset first.  Returns the number of accepted entries.
 */
size_t bootargs_parse(bootargs_t *args, const char *raw, size_t len);

/* The entry stored for @key, or NULL. */
const bootargs_entry_t *bootargs_find(const bootargs_t *args, const char *key);

/*
 * Build PID 1's argv: @argv0 first, then every entry in order as
 * "key" or "key=value".  The token text is copied into @storage; @argv
 * points into it and is NULL-terminated.  Returns argc, or -1 when the
 * vector or the storage is too small (never a partial vector).
 */
int bootargs_build_argv(const bootargs_t *args, const char *argv0,
                        char *storage, size_t storage_size,
                        char **argv, int argv_max);

#endif /* KERNEL_BOOTARGS_H */
