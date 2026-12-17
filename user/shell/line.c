// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/shell/line.c - bounded line editor and TAB completion.
 *
 * Input is read(0, &c, 1): the ordinary descriptor path.  At boot fd 0 is
 * the console object; once the console server runs it is an endpoint and
 * the read is an IPC receive, so the editor does not care which one it is
 * talking to.
 */
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>

#include "exec.h"
#include "line.h"

#define COMP_MAX 64
#define COMP_LEN 160

/*
 * Command history.  The shell is one process, so one ring is enough; the
 * ring keeps the most recent HIST_MAX non-empty, non-duplicate lines.
 */
#define HIST_MAX 16
#define HIST_LEN 1024

static char g_hist[HIST_MAX][HIST_LEN];
static int g_hist_count;
static int g_hist_head;

/* The line being edited when history browsing started. */
static char g_hist_saved[HIST_LEN];

typedef struct {
    char name[COMP_LEN];
    int is_dir;
} comp_entry;

static comp_entry g_comp[COMP_MAX];
static int g_ncomp;

static int c_strlen(const char *s)
{
    int n = 0;

    while (s && s[n])
        n++;
    return n;
}

static int c_strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

static int starts_with(const char *s, const char *prefix)
{
    while (*prefix) {
        if (*s != *prefix)
            return 0;
        s++;
        prefix++;
    }
    return 1;
}

static void out(const char *s, int n)
{
    while (n > 0) {
        int w = write(1, s, n);

        if (w <= 0)
            break;
        s += w;
        n -= w;
    }
}

static void out_str(const char *s)
{
    out(s, c_strlen(s));
}

/* Read one key.  Returns 0 on success, -1 when input is unavailable. */
static int read_key(char *c)
{
    return read(0, c, 1) == 1 ? 0 : -1;
}

static void comp_reset(void)
{
    g_ncomp = 0;
}

static void comp_add(const char *name, int is_dir)
{
    if (g_ncomp >= COMP_MAX || !name || !name[0])
        return;
    for (int i = 0; i < g_ncomp; i++) {
        if (c_strcmp(g_comp[i].name, name) == 0)
            return;
    }
    {
        int n = c_strlen(name);

        if (n >= COMP_LEN)
            n = COMP_LEN - 1;
        for (int i = 0; i < n; i++)
            g_comp[g_ncomp].name[i] = name[i];
        g_comp[g_ncomp].name[n] = '\0';
        g_comp[g_ncomp].is_dir = is_dir;
        g_ncomp++;
    }
}

/* Add every directory entry in dir that starts with prefix. */
static void scan_dir(const char *dir, const char *prefix, int with_dir_prefix)
{
    char name[256];
    char full[512];
    int fd = open(dir, O_RDONLY);

    if (fd < 0)
        return;

    while (readdir(fd, name, sizeof(name)) == 0) {
        struct mupix_stat st;
        int is_dir = 0;
        int k = 0;

        if (!starts_with(name, prefix))
            continue;

        if (with_dir_prefix) {
            for (int i = 0; dir[i] && k < (int)sizeof(full) - 1; i++)
                full[k++] = dir[i];
            if (k > 0 && full[k - 1] != '/' && k < (int)sizeof(full) - 1)
                full[k++] = '/';
        }
        for (int i = 0; name[i] && k < (int)sizeof(full) - 1; i++)
            full[k++] = name[i];
        full[k] = '\0';

        if (stat(full, &st) == 0 && st.type == MUPIX_S_IFDIR)
            is_dir = 1;
        comp_add(full, is_dir);
    }
    close(fd);
}

/* Complete a command word: builtins + executables in PATH. */
static void complete_command(const char *prefix)
{
    const char *path = 0;

    for (int i = 0; i < sh_builtin_count(); i++)
        if (starts_with(sh_builtin_name(i), prefix))
            comp_add(sh_builtin_name(i), 0);

    /* PATH is kept in the executor's environment table. */
    path = sh_env_get("PATH");
    if (!path || !*path)
        path = "/";

    {
        const char *q = path;

        for (;;) {
            const char *colon = 0;
            const char *p = q;
            char dir[256];
            int n = 0;

            while (*p && *p != ':')
                p++;
            if (*p == ':')
                colon = p;
            for (const char *r = q; r < p && n < (int)sizeof(dir) - 1; r++)
                dir[n++] = *r;
            dir[n] = '\0';
            if (n == 0)
                dir[0] = '.', dir[1] = '\0';

            scan_dir(dir, prefix, 0);

            if (!colon)
                break;
            q = colon + 1;
        }
    }
}

/* Complete a path word: the directory part of the prefix. */
static void complete_path(const char *word)
{
    char dir[512];
    const char *base;
    const char *slash = 0;

    for (const char *p = word; *p; p++)
        if (*p == '/')
            slash = p;

    if (slash) {
        int n = (int)(slash - word);

        if (n == 0) {
            dir[0] = '/';
            dir[1] = '\0';
        } else {
            for (int i = 0; i < n && i < (int)sizeof(dir) - 1; i++)
                dir[i] = word[i];
            dir[n] = '\0';
        }
        base = slash + 1;
    } else {
        dir[0] = '.';
        dir[1] = '\0';
        base = word;
    }

    scan_dir(dir, base, slash != 0);
}

static void replace_word(char *buf, int *len, int cap, int start,
                         const comp_entry *c)
{
    const int old = *len - start;
    const int n = c_strlen(c->name);
    int k = *len;

    for (int i = old; i < n && k < cap - 2; i++)
        buf[k++] = c->name[i];
    buf[k++] = c->is_dir ? '/' : ' ';
    *len = k;
    buf[*len] = '\0';

    /* Echo only the newly completed suffix plus the delimiter. */
    for (int i = old; i < n; i++)
        out(&c->name[i], 1);
    out(c->is_dir ? "/" : " ", 1);
}

static void do_complete(char *buf, int *len, int cap, const char *prompt)
{
    int start = *len;

    while (start > 0 && buf[start - 1] != ' ' && buf[start - 1] != '\t')
        start--;

    comp_reset();
    if (start == 0) {
        int has_slash = 0;

        for (int i = 0; i < *len; i++)
            if (buf[i] == '/')
                has_slash = 1;
        if (has_slash)
            complete_path(&buf[start]);
        else
            complete_command(&buf[start]);
    } else {
        complete_path(&buf[start]);
    }

    if (g_ncomp == 1) {
        replace_word(buf, len, cap, start, &g_comp[0]);
    } else if (g_ncomp > 1) {
        out_str("\n");
        for (int i = 0; i < g_ncomp; i++) {
            out_str(g_comp[i].name);
            if (g_comp[i].is_dir)
                out_str("/");
            out_str("\n");
        }
        out_str(prompt);
        out(buf, *len);
    }
}

static void erase_one(void)
{
    out("\b \b", 3);
}

/* Append @line to the history ring (skipping empty and duplicate lines). */
static void hist_add(const char *line)
{
    int n = c_strlen(line);

    if (n == 0)
        return;
    if (g_hist_count > 0) {
        int last = (g_hist_head + HIST_MAX - 1) % HIST_MAX;

        if (c_strcmp(g_hist[last], line) == 0)
            return;
    }
    if (n >= HIST_LEN)
        n = HIST_LEN - 1;
    for (int i = 0; i < n; i++)
        g_hist[g_hist_head][i] = line[i];
    g_hist[g_hist_head][n] = '\0';
    g_hist_head = (g_hist_head + 1) % HIST_MAX;
    if (g_hist_count < HIST_MAX)
        g_hist_count++;
}

/* Entry @back steps into the past (0 = most recent), or NULL. */
static const char *hist_get(int back)
{
    if (back < 0 || back >= g_hist_count)
        return NULL;
    return g_hist[(g_hist_head + HIST_MAX - 1 - back) % HIST_MAX];
}

/*
 * Redraw prompt + buffer and put the terminal cursor back at @cursor.
 * @displayed tracks how many buffer bytes are currently on screen so a
 * shorter line erases the old tail.
 */
static void render(const char *prompt, const char *buf, int len, int cursor,
                   int *displayed)
{
    int i;

    out("\r", 1);
    out_str(prompt);
    out(buf, len);
    for (i = len; i < *displayed; i++)
        out(" ", 1);
    *displayed = len;
    for (i = cursor; i < len; i++)
        out("\b", 1);
}

/* Copy @src into buf (bounded), returning the new length. */
static int line_set(char *buf, int cap, const char *src)
{
    int n = c_strlen(src);

    if (n > cap - 1)
        n = cap - 1;
    for (int i = 0; i < n; i++)
        buf[i] = src[i];
    buf[n] = '\0';
    return n;
}

/*
 * Handle one escape sequence (ESC [ X).  Returns 1 when it was consumed.
 * Arrow keys: A history older, B history newer, C cursor right,
 * D cursor left.
 */
static int handle_escape(char *buf, int cap, int *len, int *cursor,
                         int *hist_pos, const char *prompt, int *displayed)
{
    char c2;
    char c3;

    if (read_key(&c2) < 0)
        return 1;
    if (c2 != '[') {
        /* Lone ESC or an unknown escape: ignore it. */
        return 1;
    }
    if (read_key(&c3) < 0)
        return 1;

    if (c3 == 'A') { /* Up: older history entry */
        if (*hist_pos == -1) {
            int n = *len;

            if (n >= HIST_LEN)
                n = HIST_LEN - 1;
            for (int i = 0; i < n; i++)
                g_hist_saved[i] = buf[i];
            g_hist_saved[n] = '\0';
        }
        if (*hist_pos + 1 < g_hist_count) {
            (*hist_pos)++;
            *len = line_set(buf, cap, hist_get(*hist_pos));
            *cursor = *len;
            render(prompt, buf, *len, *cursor, displayed);
        }
    } else if (c3 == 'B') { /* Down: newer history entry */
        if (*hist_pos >= 0) {
            (*hist_pos)--;
            if (*hist_pos == -1)
                *len = line_set(buf, cap, g_hist_saved);
            else
                *len = line_set(buf, cap, hist_get(*hist_pos));
            *cursor = *len;
            render(prompt, buf, *len, *cursor, displayed);
        }
    } else if (c3 == 'C') { /* Right */
        if (*cursor < *len) {
            (*cursor)++;
            out(buf + *cursor - 1, 1);
        }
    } else if (c3 == 'D') { /* Left */
        if (*cursor > 0) {
            (*cursor)--;
            out("\b", 1);
        }
    }
    return 1;
}

int sh_line_read(char *buf, int cap, const char *prompt, const char *path)
{
    int len = 0;
    int cursor = 0;
    int displayed = 0;
    int hist_pos = -1; /* not browsing history */

    (void)path; /* PATH is read from the executor environment. */
    if (cap <= 0)
        return -1;
    buf[0] = '\0';

    for (;;) {
        char c;

        if (read_key(&c) < 0)
            return -1;

        if (c == '\n' || c == '\r') {
            out("\n", 1);
            buf[len] = '\0';
            hist_add(buf);
            return len;
        }
        if (c == 0x1b) { /* ESC: arrow keys and friends */
            handle_escape(buf, cap, &len, &cursor, &hist_pos, prompt,
                          &displayed);
            continue;
        }
        if (c == 0x08 || c == 0x7f) {
            if (cursor > 0) {
                for (int i = cursor - 1; i < len - 1; i++)
                    buf[i] = buf[i + 1];
                len--;
                cursor--;
                buf[len] = '\0';
                render(prompt, buf, len, cursor, &displayed);
            }
            continue;
        }
        if (c == 0x15) { /* Ctrl-U */
            len = 0;
            cursor = 0;
            buf[0] = '\0';
            render(prompt, buf, len, cursor, &displayed);
            continue;
        }
        if (c == 0x04) { /* Ctrl-D */
            if (len == 0)
                return -1;
            continue;
        }
        if (c == '\t') {
            if (cursor == len) {
                do_complete(buf, &len, cap, prompt);
                cursor = len;
                displayed = len;
            }
            continue;
        }
        if (c >= 32 && c <= 126) {
            if (len < cap - 1) {
                for (int i = len; i > cursor; i--)
                    buf[i] = buf[i - 1];
                buf[cursor] = c;
                len++;
                cursor++;
                buf[len] = '\0';
                render(prompt, buf, len, cursor, &displayed);
            }
            continue;
        }
    }
}
