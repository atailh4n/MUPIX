/*
 * user/shell/line.c - bounded line editor and TAB completion.
 *
 * Input is syscall 11 ("read one key"): it takes a buffer and a size, not
 * a file descriptor.  fd 0 does not exist on MUPIX, so this is the only
 * console input path.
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
    return syscall(11, (uintptr_t)c, 1, 0) == 1 ? 0 : -1;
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

int sh_line_read(char *buf, int cap, const char *prompt, const char *path)
{
    int len = 0;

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
            return len;
        }
        if (c == 0x08 || c == 0x7f) {
            if (len > 0) {
                len--;
                erase_one();
            }
            continue;
        }
        if (c == 0x15) { /* Ctrl-U */
            while (len > 0) {
                len--;
                erase_one();
            }
            continue;
        }
        if (c == 0x04) { /* Ctrl-D */
            if (len == 0)
                return -1;
            continue;
        }
        if (c == '\t') {
            do_complete(buf, &len, cap, prompt);
            continue;
        }
        if (c >= 32 && c <= 126) {
            if (len < cap - 1) {
                buf[len++] = c;
                buf[len] = '\0';
                out(&c, 1);
            }
            continue;
        }
    }
}
