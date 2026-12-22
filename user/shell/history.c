// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/shell/history.c - persistent, bounded command history and
 * csh-style "!" history expansion (plan 00 H1-H3).
 *
 * File format: one command per line, '\n' terminated, no embedded
 * newlines.  Appends are a single O_APPEND write per record, so
 * concurrent shells never interleave a record; there is no locking and
 * on a load race the newest writer wins.  The file is 0600 and is
 * rotated to "<path>.1" once it grows past HIST_FILE_MAX.
 */
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include "history.h"

#if defined(HISTORY_HOST_TEST)
#include <stdio.h> /* rename(2); not part of the MUPIX ABI yet */
#endif

#define HIST_PATH_MAX 512
#define HIST_IO_CHUNK 512

static char g_hist[HISTSIZE][HIST_LEN];
static int g_count; /* entries in the ring */
static int g_head;  /* next slot to write */

static char g_path[HIST_PATH_MAX];
static int g_have_path;
static int g_unsaved; /* newest entries not yet appended to g_path */

/* ------------------------------------------------------------------ */
/* Small helpers (the in-tree libc has no strncmp/strchr/strstr)       */
/* ------------------------------------------------------------------ */

static int hist_strlen(const char *s)
{
    int n = 0;

    while (s && s[n])
        n++;
    return n;
}

static int hist_strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

static int hist_strncmp(const char *a, const char *b, int n)
{
    for (int i = 0; i < n; i++) {
        if (a[i] != b[i])
            return (unsigned char)a[i] - (unsigned char)b[i];
        if (!a[i])
            return 0;
    }
    return 0;
}

static int hist_contains(const char *hay, const char *needle, int nlen)
{
    int hlen = hist_strlen(hay);

    for (int i = 0; i + nlen <= hlen; i++)
        if (hist_strncmp(hay + i, needle, nlen) == 0)
            return 1;
    return 0;
}

static const char *hist_strchr(const char *s, char c)
{
    while (s && *s) {
        if (*s == c)
            return s;
        s++;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* In-memory ring                                                     */
/* ------------------------------------------------------------------ */

/* Push one line, skipping empty and consecutive-duplicate entries. */
static int hist_push(const char *line)
{
    int n = hist_strlen(line);
    int slot = g_head;

    if (n == 0)
        return 0;
    if (n > HIST_LEN - 1)
        n = HIST_LEN - 1;
    for (int i = 0; i < n; i++)
        g_hist[slot][i] = line[i];
    g_hist[slot][n] = '\0';

    if (g_count > 0) {
        int prev = (g_head + HISTSIZE - 1) % HISTSIZE;

        if (hist_strcmp(g_hist[prev], g_hist[slot]) == 0)
            return 0;
    }
    g_head = (g_head + 1) % HISTSIZE;
    if (g_count < HISTSIZE)
        g_count++;
    return 1;
}

const char *history_get(int back)
{
    if (back < 0 || back >= g_count)
        return 0;
    return g_hist[(g_head + HISTSIZE - 1 - back) % HISTSIZE];
}

int history_count(void)
{
    return g_count;
}

int history_add(const char *line)
{
    int added;

    if (!line)
        return 0;
    added = hist_push(line);
    if (added && g_have_path && g_unsaved < HISTSIZE)
        g_unsaved++;
    return added;
}

void history_clear(void)
{
    g_count = 0;
    g_head = 0;
    g_unsaved = 0;
    g_have_path = 0;
    g_path[0] = '\0';
}

/* ------------------------------------------------------------------ */
/* Reading the history file                                           */
/* ------------------------------------------------------------------ */

static int hist_set_path(const char *path)
{
    int n = hist_strlen(path);

    if (n == 0 || n >= HIST_PATH_MAX)
        return -1;
    for (int i = 0; i < n; i++)
        g_path[i] = path[i];
    g_path[n] = '\0';
    g_have_path = 1;
    return 0;
}

/* Read exactly @n bytes unless EOF comes first; -1 on error. */
static int hist_read_full(int fd, void *buf, int n)
{
    char *p = buf;
    int done = 0;

    while (done < n) {
        int r = read(fd, p + done, n - done);

        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (r == 0)
            break;
        done += r;
    }
    return done;
}

static int hist_read_at(int fd, long off, void *buf, int n)
{
    if (lseek(fd, off, SEEK_SET) < 0)
        return -1;
    return hist_read_full(fd, buf, n);
}

/*
 * Offset of the first byte of the last @want records, or 0 when the file
 * has that many or fewer.  Scans backwards from the end, so a large file
 * costs only a bounded read instead of being loaded whole.  A final
 * unterminated line counts as a record.
 */
static long hist_last_start(int fd, long size, int want)
{
    char buf[HIST_IO_CHUNK];
    int count = 0;
    long pos = size;

    if (size <= 0 || want <= 0)
        return 0;

    if (hist_read_at(fd, size - 1, buf, 1) == 1 && buf[0] != '\n')
        count = 1; /* virtual newline after the trailing partial line */

    while (pos > 0) {
        int n = pos > HIST_IO_CHUNK ? HIST_IO_CHUNK : (int)pos;
        long base = pos - n;

        if (hist_read_at(fd, base, buf, n) != n)
            return -1;
        for (int i = n - 1; i >= 0; i--) {
            if (buf[i] != '\n')
                continue;
            count++;
            if (count == want + 1)
                return base + i + 1;
        }
        pos = base;
    }
    return 0;
}

/* Feed every line from @start through the ring filter. */
static int hist_read_records(int fd, long start)
{
    char chunk[HIST_IO_CHUNK];
    char line[HIST_LEN];
    int len = 0;

    if (lseek(fd, start, SEEK_SET) < 0)
        return -1;
    for (;;) {
        int n = read(fd, chunk, sizeof(chunk));

        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            break;
        for (int i = 0; i < n; i++) {
            char c = chunk[i];

            if (c == '\n') {
                line[len] = '\0';
                hist_push(line);
                len = 0;
            } else if (len < HIST_LEN - 1) {
                line[len++] = c;
            }
        }
    }
    if (len > 0) {
        line[len] = '\0';
        hist_push(line);
    }
    return 0;
}

int history_load(const char *path)
{
    int fd;
    long size;
    long start;
    int rc;

    history_clear();
    if (!path)
        return 0;
    if (hist_set_path(path) < 0)
        return -1;

    fd = openat(AT_FDCWD, path, O_RDONLY, 0);
    if (fd < 0) {
        if (errno == ENOENT)
            return 0;
        g_have_path = 0;
        return -1;
    }

    size = (long)lseek(fd, 0, SEEK_END);
    if (size < 0) {
        close(fd);
        g_have_path = 0;
        return -1;
    }
    start = hist_last_start(fd, size, HISTFILESIZE);
    if (start < 0) {
        close(fd);
        return -1;
    }
    rc = hist_read_records(fd, start);
    close(fd);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Appending to the history file                                      */
/* ------------------------------------------------------------------ */

static int hist_open_append(void)
{
    int fd;

    /*
     * Mode 0600 where the filesystem has permission bits; the MUPIX
     * openat() ignores the mode argument (FAT32 carries none).
     */
    do {
        fd = openat(AT_FDCWD, g_path, O_WRONLY | O_APPEND | O_CREAT, 0600);
    } while (fd < 0 && errno == EINTR);
    return fd;
}

static int hist_rotate(void)
{
    char rotated[HIST_PATH_MAX + 3];
    int n = hist_strlen(g_path);
    int fd;

    if (n + 2 >= (int)sizeof(rotated))
        return -1;
    for (int i = 0; i < n; i++)
        rotated[i] = g_path[i];
    rotated[n] = '.';
    rotated[n + 1] = '1';
    rotated[n + 2] = '\0';

#if defined(HISTORY_HOST_TEST)
    if (rename(g_path, rotated) == 0)
        return 0;
#endif
    /*
     * The MUPIX ABI has no rename(2) yet, so the target build truncates
     * in place: the size bound still holds, only the old records are
     * dropped instead of being kept as ".1".
     */
    do {
        fd = openat(AT_FDCWD, g_path, O_WRONLY | O_TRUNC, 0);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0)
        return -1;
    close(fd);
    return 0;
}

/* Append one record with a single O_APPEND write. */
static int hist_append(const char *line)
{
    char buf[HIST_LEN + 1];
    int n = hist_strlen(line);
    long size;
    int fd;
    int w;

    if (n > HIST_LEN - 1)
        n = HIST_LEN - 1;
    for (int i = 0; i < n; i++)
        buf[i] = line[i];
    buf[n++] = '\n';

    fd = hist_open_append();
    if (fd < 0)
        return -1;

    size = (long)lseek(fd, 0, SEEK_END);
    if (size > HIST_FILE_MAX) {
        close(fd);
        if (hist_rotate() < 0)
            return -1;
        fd = hist_open_append();
        if (fd < 0)
            return -1;
    }

    w = write(fd, buf, n);
    close(fd);
    return w == n ? 0 : -1;
}

int history_save(void)
{
    int rc = 0;

    if (!g_have_path) {
        g_unsaved = 0;
        return 0;
    }
    while (g_unsaved > 0) {
        const char *line = history_get(g_unsaved - 1);

        if (!line) {
            g_unsaved = 0;
            break;
        }
        if (hist_append(line) < 0) {
            rc = -1;
            break;
        }
        g_unsaved--;
    }
    return rc;
}

/* ------------------------------------------------------------------ */
/* History expansion                                                  */
/* ------------------------------------------------------------------ */

static int hist_put(char *out, int *o, int cap, const char *s, int n)
{
    if (n < 0)
        n = hist_strlen(s);
    if (*o + n > cap - 1)
        return -1;
    for (int i = 0; i < n; i++)
        out[(*o)++] = s[i];
    return 0;
}

/* Bounds of 0-based word @index in @s; -1 when there is no such word. */
static int hist_word(const char *s, int index, int *start, int *end)
{
    int i = 0;
    int w = 0;
    int n = hist_strlen(s);

    while (i < n) {
        int st;

        while (i < n && (s[i] == ' ' || s[i] == '\t'))
            i++;
        if (i >= n)
            break;
        st = i;
        while (i < n && s[i] != ' ' && s[i] != '\t')
            i++;
        if (w == index) {
            *start = st;
            *end = i;
            return 0;
        }
        w++;
    }
    return -1;
}

/* !^ : first argument of the event. */
static int hist_append_arg(char *out, int *o, int cap, const char *event)
{
    int start;
    int end;

    if (hist_word(event, 1, &start, &end) < 0)
        return -1;
    return hist_put(out, o, cap, event + start, end - start);
}

/* !$ : last word of the event. */
static int hist_append_last(char *out, int *o, int cap, const char *event)
{
    int start = 0;
    int end = 0;
    int w = 0;

    while (hist_word(event, w, &start, &end) == 0)
        w++;
    if (w == 0)
        return -1;
    return hist_put(out, o, cap, event + start, end - start);
}

/* !* : every word of the event after the command word. */
static int hist_append_star(char *out, int *o, int cap, const char *event)
{
    int start;
    int end;
    int n = hist_strlen(event);

    if (hist_word(event, 1, &start, &end) < 0)
        return 0; /* no arguments: expands to nothing */
    end = n;
    while (end > start && (event[end - 1] == ' ' || event[end - 1] == '\t'))
        end--;
    return hist_put(out, o, cap, event + start, end - start);
}

static const char *hist_find_prefix(const char *prefix, int len)
{
    for (int back = 0; back < g_count; back++) {
        const char *e = history_get(back);

        if (hist_strncmp(e, prefix, len) == 0)
            return e;
    }
    return 0;
}

static const char *hist_find_substr(const char *needle, int len)
{
    for (int back = 0; back < g_count; back++) {
        const char *e = history_get(back);

        if (hist_contains(e, needle, len))
            return e;
    }
    return 0;
}

/* Parse a decimal number, capping at a value no history can hold. */
static int hist_read_number(const char **pp)
{
    const char *p = *pp;
    int n = 0;

    while (*p >= '0' && *p <= '9') {
        if (n > 100000)
            return -1;
        n = n * 10 + (*p - '0');
        p++;
    }
    *pp = p;
    return n;
}

/*
 * Expand the reference starting at @p ('!').  Returns 1 and sets
 * *consumed when it expanded, 0 when the '!' is literal, -1 when the
 * reference is bad.  The replacement is appended to out[*o].
 */
static int hist_expand_ref(const char *p, int *consumed, char *out, int *o,
                           int cap)
{
    const char *q = p + 1;
    const char *event = 0;
    int designator = 0; /* 0 whole event, 1 !^, 2 !$, 3 !* */
    int rc;

    if (!*q)
        return 0; /* trailing '!' is literal */
    if (*q == ' ' || *q == '\t' || *q == '\n' || *q == '=' || *q == '(')
        return 0;

    if (*q == '!') {
        event = history_get(0);
        q++;
    } else if (*q == '$' || *q == '*' || *q == '^') {
        event = history_get(0);
        designator = *q == '$' ? 2 : (*q == '*' ? 3 : 1);
        q++;
    } else if (*q == '-') {
        const char *d = q + 1;
        int n = hist_read_number(&d);

        if (d == q + 1)
            return 0; /* lone "!-" is literal */
        if (n < 0)
            return -1;
        event = history_get(n - 1);
        q = d;
    } else if (*q >= '0' && *q <= '9') {
        const char *d = q;
        int n = hist_read_number(&d);

        if (n < 0)
            return -1;
        if (n >= 1)
            event = history_get(g_count - n);
        q = d;
    } else if (*q == '?') {
        const char *end = hist_strchr(q + 1, '?');

        if (!end)
            return 0; /* unterminated: literal */
        event = hist_find_substr(q + 1, (int)(end - (q + 1)));
        q = end + 1;
    } else {
        const char *start = q;

        while (*q && *q != ' ' && *q != '\t' && *q != '\n' && *q != ':' &&
               *q != '?' && *q != '!' && *q != '\'' && *q != '"' &&
               *q != '\\' && *q != '$' && *q != '*' && *q != '^')
            q++;
        if (q == start)
            return 0; /* e.g. !' or !" stays literal */
        event = hist_find_prefix(start, (int)(q - start));
    }

    if (!event)
        return -1;

    if (designator == 1)
        rc = hist_append_arg(out, o, cap, event);
    else if (designator == 2)
        rc = hist_append_last(out, o, cap, event);
    else if (designator == 3)
        rc = hist_append_star(out, o, cap, event);
    else
        rc = hist_put(out, o, cap, event, -1);
    if (rc < 0)
        return -1;

    *consumed = (int)(q - p);
    return 1;
}

int history_expand(const char *line, char *out, int cap, int *changed)
{
    int o = 0;
    int ch = 0;
    int single = 0;
    int dbl = 0;

    if (changed)
        *changed = 0;
    if (!line || !out || cap <= 0)
        return -1;

    while (*line) {
        char c = *line;

        if (single) {
            if (c == '\'')
                single = 0;
            if (hist_put(out, &o, cap, &c, 1) < 0)
                return -1;
            line++;
            continue;
        }
        if (c == '\\' && line[1]) {
            if (hist_put(out, &o, cap, line, 2) < 0)
                return -1;
            line += 2;
            continue;
        }
        if (c == '\'' && !dbl) {
            single = 1;
            if (hist_put(out, &o, cap, &c, 1) < 0)
                return -1;
            line++;
            continue;
        }
        if (c == '"') {
            dbl = !dbl;
            if (hist_put(out, &o, cap, &c, 1) < 0)
                return -1;
            line++;
            continue;
        }
        if (c == '!') {
            int consumed = 0;
            int rc = hist_expand_ref(line, &consumed, out, &o, cap);

            if (rc < 0)
                return -1;
            if (rc > 0) {
                ch = 1;
                line += consumed;
                continue;
            }
        }
        if (hist_put(out, &o, cap, &c, 1) < 0)
            return -1;
        line++;
    }
    out[o] = '\0';
    if (changed)
        *changed = ch;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Default path                                                       */
/* ------------------------------------------------------------------ */

int history_path(char *buf, int cap, const char *home)
{
    static const char name[] = ".mupix_history";
    int n = 0;

    if (!buf || cap <= 0)
        return -1;
    if (home && home[0]) {
        while (home[n] && n < cap - 1) {
            buf[n] = home[n];
            n++;
        }
        if (n > 0 && buf[n - 1] != '/') {
            if (n >= cap - 1) {
                buf[cap - 1] = '\0';
                return -1;
            }
            buf[n++] = '/';
        }
    } else if (n < cap - 1) {
        buf[n++] = '/';
    }
    for (int i = 0; name[i]; i++) {
        if (n >= cap - 1) {
            buf[cap - 1] = '\0';
            return -1;
        }
        buf[n++] = name[i];
    }
    buf[n] = '\0';
    return 0;
}
