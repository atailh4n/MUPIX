// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/bootargs.h>
#include <kernel/console.h>
#include <string.h>

/*
 * Boot argument parser (plan 0.10-03 §3.1).
 *
 * Fixed-size output, no allocation: this runs early in the boot path,
 * before (or just after) the heap exists.  The kernel validates the shape
 * only; every key is interpreted by PID 1 (init) later.
 */

static bool is_separator(char c)
{
    return c == ' ' || c == '\t';
}

static bool key_char_ok(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
           c == '.' || c == '-';
}

static bool value_char_ok(char c)
{
    return c >= 0x21 && c <= 0x7e;
}

static void log_prefix(size_t token_no)
{
    console_puts("bootargs: rejected token #");
    console_putdec((uint32_t)token_no);
    console_puts(" (");
}

static void log_reject(size_t token_no, const char *reason)
{
    log_prefix(token_no);
    console_puts(reason);
    console_puts(")\n");
}

/* Drop every entry; the table keeps its fixed storage. */
void bootargs_reset(bootargs_t *args)
{
    if (args)
        args->count = 0;
}

/* Validate and store one bootloader command line (see the header). */
size_t bootargs_parse(bootargs_t *args, const char *raw, size_t len)
{
    if (!args)
        return 0;

    bootargs_reset(args);
    if (!raw || len == 0)
        return 0;

    /*
     * The raw command line is bounded: keep the first BOOTARGS_RAW_MAX
     * bytes but never a partial token.  If the byte just before the limit
     * is not a separator, walk back to the end of the previous token.
     */
    if (len > BOOTARGS_RAW_MAX)
    {
        size_t keep = BOOTARGS_RAW_MAX;

        while (keep > 0 && !is_separator(raw[keep - 1]))
            keep--;
        console_puts("bootargs: command line longer than ");
        console_putdec(BOOTARGS_RAW_MAX);
        console_puts(" bytes, truncated at a token boundary\n");
        len = keep;
    }

    size_t pos = 0;
    size_t token_no = 0;

    while (pos < len)
    {
        while (pos < len && is_separator(raw[pos]))
            pos++;
        if (pos >= len)
            break;

        const size_t start = pos;
        while (pos < len && !is_separator(raw[pos]))
            pos++;

        const char *token = raw + start;
        const size_t token_len = pos - start;
        token_no++;

        /* The first '=' splits key and value; later ones stay in the value. */
        size_t eq = token_len;
        for (size_t i = 0; i < token_len; i++)
        {
            if (token[i] == '=')
            {
                eq = i;
                break;
            }
        }

        const char *reason = NULL;

        if (eq == 0)
            reason = "empty key";
        else if (eq > BOOTARGS_KEY_MAX)
            reason = "key too long";
        else
        {
            for (size_t i = 0; i < eq; i++)
            {
                if (!key_char_ok(token[i]))
                {
                    reason = "invalid key character";
                    break;
                }
            }
        }

        const size_t value_len = eq < token_len ? token_len - eq - 1 : 0;
        if (!reason && eq < token_len)
        {
            if (value_len > BOOTARGS_VALUE_MAX)
                reason = "value too long";
            else
            {
                for (size_t i = 0; i < value_len; i++)
                {
                    if (!value_char_ok(token[eq + 1 + i]))
                    {
                        reason = "invalid value character";
                        break;
                    }
                }
            }
        }

        if (!reason && args->count >= BOOTARGS_MAX_TOKENS)
            reason = "too many tokens";

        if (reason)
        {
            log_reject(token_no, reason);
            continue;
        }

        /* Last value wins; the entry keeps its first position. */
        size_t slot = args->count;
        for (size_t i = 0; i < args->count; i++)
        {
            if (memcmp(args->entries[i].key, token, eq) == 0 &&
                args->entries[i].key[eq] == '\0')
            {
                slot = i;
                break;
            }
        }
        const bool duplicate = slot < args->count;

        bootargs_entry_t *entry = &args->entries[slot];
        memcpy(entry->key, token, eq);
        entry->key[eq] = '\0';
        if (eq < token_len)
        {
            memcpy(entry->value, token + eq + 1, value_len);
            entry->value[value_len] = '\0';
            entry->has_value = true;
        }
        else
        {
            entry->value[0] = '\0';
            entry->has_value = false;
        }

        if (duplicate)
        {
            console_puts("bootargs: duplicate key '");
            console_puts(entry->key);
            console_puts("', last value wins\n");
        }
        else
        {
            args->count++;
        }
    }

    return args->count;
}

/* The accepted entry for @key, or NULL (see the header). */
const bootargs_entry_t *bootargs_find(const bootargs_t *args, const char *key)
{
    if (!args || !key)
        return NULL;
    for (size_t i = 0; i < args->count; i++)
    {
        if (strcmp(args->entries[i].key, key) == 0)
            return &args->entries[i];
    }
    return NULL;
}

/* Turn the table into PID 1's argv (see the header). */
int bootargs_build_argv(const bootargs_t *args, const char *argv0,
                        char *storage, size_t storage_size,
                        char **argv, int argv_max)
{
    if (!args || !argv0 || !storage || !argv || argv_max < 2)
        return -1;

    size_t used = 0;
    int argc = 0;

    argv[argc++] = (char *)argv0;

    for (size_t i = 0; i < args->count; i++)
    {
        const bootargs_entry_t *entry = &args->entries[i];
        const size_t key_len = strlen(entry->key);
        const size_t value_len = entry->has_value ? strlen(entry->value) : 0;
        const size_t text_len =
            key_len + (entry->has_value ? 1 + value_len : 0);
        const size_t need = text_len + 1;

        if (argc + 1 >= argv_max || used + need > storage_size)
            return -1;

        char *out = storage + used;
        memcpy(out, entry->key, key_len);
        size_t n = key_len;
        if (entry->has_value)
        {
            out[n++] = '=';
            memcpy(out + n, entry->value, value_len);
            n += value_len;
        }
        out[n] = '\0';
        used += n + 1;
        argv[argc++] = out;
    }

    argv[argc] = NULL;
    return argc;
}
