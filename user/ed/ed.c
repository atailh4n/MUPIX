// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * ed - a small line editor.
 *
 * Line-oriented on purpose: it needs no terminal control, so it works
 * on the VGA text console, over serial and inside the framebuffer
 * console alike.  A full-screen editor would be a display-server client
 * (drawing into a window surface) and is a separate program.
 *
 * Commands: [addr][,addr]cmd
 *   addr     a line number, '.' (current), '$' (last)
 *   a        append after addr (default '$')
 *   i        insert before addr (default '.')
 *   c        change addr lines (default '.')
 *   d        delete addr lines (default '.')
 *   p        print addr lines (default '.')
 *   n        print with line numbers
 *   w [file] write the buffer (default the file name)
 *   r file   read a file into the buffer after addr (default '$')
 *   e file   edit another file (discarding changes only with e!)
 *   =        print the buffer line count
 *   q        quit (q! discards unsaved changes)
 *   h        this help
 * Text lines after a/i/c end at a single '.'.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>

#define MAX_LINES 4096
#define MAX_LEN   256

/* strncpy is not in the minimal libc; this is the bounded copy we need. */
static void copy_str(char *dst, const char *src, int cap)
{
    int i = 0;

    while (src[i] && i < cap - 1)
    {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static char buf[MAX_LINES][MAX_LEN];
static int nlines;
static int cur = 1;       /* 1-based current line */
static int modified;
static char filename[256];

/* Read one line from the console into s (bounded).  Returns length or -1. */
static int read_line(char *s, int cap)
{
    int n = 0;
    char c;

    while (n < cap - 1)
    {
        if (read(0, &c, 1) != 1)
            return -1;
        if (c == '\n')
            break;
        s[n++] = c;
    }
    s[n] = '\0';
    return n;
}

static void put_dec(int v)
{
    char d[12];
    int i = 0;

    if (v == 0)
    {
        putchar('0');
        return;
    }
    while (v > 0 && i < (int)sizeof(d))
    {
        d[i++] = (char)('0' + v % 10);
        v /= 10;
    }
    while (i > 0)
        putchar(d[--i]);
}

static void print_line(int n, int numbered)
{
    if (numbered)
    {
        put_dec(n);
        putchar('\t');
    }
    printf("%s\n", buf[n - 1]);
}

static void delete_range(int from, int to)
{
    int count = to - from + 1;

    for (int i = from - 1; i + count < nlines; i++)
        memcpy(buf[i], buf[i + count], MAX_LEN);
    nlines -= count;
    modified = 1;
    if (nlines == 0)
        cur = 1;
    else if (cur > nlines)
        cur = nlines;
}

static int insert_lines(int at, int *added)
{
    char line[MAX_LEN];

    *added = 0;
    for (;;)
    {
        if (read_line(line, sizeof(line)) < 0)
            return -1;
        if (strcmp(line, ".") == 0)
            return 0;
        if (nlines >= MAX_LINES)
        {
            printf("ed: buffer full\n");
            continue;
        }
        for (int i = nlines; i > at + *added; i--)
            memcpy(buf[i], buf[i - 1], MAX_LEN);
        copy_str(buf[at + *added], line, MAX_LEN);
        (*added)++;
        nlines++;
    }
}

static int load_file(const char *name)
{
    char line[MAX_LEN];
    int fd = open(name, O_RDONLY);
    int n = 0, len = 0;

    if (fd < 0)
    {
        printf("? cannot open %s\n", name);
        return -1;
    }
    while (n < MAX_LINES)
    {
        char c;
        int r = read(fd, &c, 1);

        if (r <= 0)
            break;
        if (c == '\n')
        {
            line[len] = '\0';
            copy_str(buf[n], line, MAX_LEN);
            n++;
            len = 0;
        }
        else if (len < MAX_LEN - 1)
        {
            line[len++] = c;
        }
    }
    if (len > 0 && n < MAX_LINES)
    {
        line[len] = '\0';
        copy_str(buf[n], line, MAX_LEN);
        n++;
    }
    close(fd);
    nlines = n;
    cur = nlines > 0 ? nlines : 1;
    printf("%d\n", nlines);
    return 0;
}

static int save_file(const char *name)
{
    int fd = open(name, O_CREAT | O_TRUNC | O_WRONLY);

    if (fd < 0)
    {
        printf("? cannot create %s\n", name);
        return -1;
    }
    for (int i = 0; i < nlines; i++)
    {
        int len = (int)strlen(buf[i]);
        buf[i][len] = '\n';
        if (write(fd, buf[i], len + 1) != len + 1)
        {
            close(fd);
            printf("? write error\n");
            return -1;
        }
        buf[i][len] = '\0';
    }
    close(fd);
    modified = 0;
    printf("%d\n", nlines);
    return 0;
}

/* Parse one address at *p.  Returns -1 when there is none. */
static int parse_addr(const char **p)
{
    const char *s = *p;

    if (*s == '.')
    {
        (*p)++;
        return cur;
    }
    if (*s == '$')
    {
        (*p)++;
        return nlines;
    }
    if (*s >= '0' && *s <= '9')
    {
        int v = 0;

        while (*s >= '0' && *s <= '9')
            v = v * 10 + (*s++ - '0');
        *p = s;
        return v;
    }
    return -1;
}

static void help(void)
{
    printf("ed commands: [addr][,addr]a i c d p n | w [file] | r file | "
           "e file | = | q[!] | Q | h\n"
           "addresses: number, '.', '$';  text ends with '.'\n");
}

int main(int argc, char **argv)
{
    char cmd[MAX_LEN];

    if (argc > 1)
    {
        copy_str(filename, argv[1], sizeof(filename));
        load_file(filename);
    }

    for (;;)
    {
        if (read_line(cmd, sizeof(cmd)) < 0)
            break;

        const char *p = cmd;
        int a1 = parse_addr(&p);
        int a2 = a1;

        if (*p == ',')
        {
            p++;
            a2 = parse_addr(&p);
        }

        const char c = *p;
        if (c == '\0')
        {
            /* Bare address: set the current line and print nothing. */
            if (a1 > 0)
                cur = a1;
            continue;
        }
        p++;

        /* Defaults for the addressed range. */
        int from, to;
        if (a1 < 0 && a2 < 0)
        {
            from = to = (c == 'a' || c == 'r') ? nlines : cur;
        }
        else if (a1 < 0)
        {
            from = to = a2;
        }
        else if (a2 < 0)
        {
            from = to = a1;
        }
        else
        {
            from = a1;
            to = a2;
        }

        if ((from < 1 && c != 'a' && c != 'i' && c != 'r' && c != 'w' &&
             c != 'e' && c != 'q' && c != 'h' && c != '=') ||
            to > nlines || from > to)
        {
            printf("?\n");
            continue;
        }

        switch (c)
        {
        case 'a':
        {
            int added = 0;

            if (insert_lines(to, &added) == 0)
            {
                cur = to + added;
                if (added > 0)
                    modified = 1;
            }
            break;
        }
        case 'i':
        {
            int added = 0;

            if (insert_lines(from - 1, &added) == 0)
            {
                cur = from;
                if (added > 0)
                    modified = 1;
            }
            break;
        }
        case 'c':
        {
            int added = 0;

            delete_range(from, to);
            cur = from <= nlines ? from : nlines;
            if (insert_lines(from - 1, &added) == 0)
            {
                cur = from + added - 1;
                if (cur < 1)
                    cur = 1;
            }
            break;
        }
        case 'd':
            delete_range(from, to);
            break;
        case 'p':
        case 'n':
            for (int i = from; i <= to; i++)
                print_line(i, c == 'n');
            cur = to;
            break;
        case 'w':
        {
            const char *name = p;
            while (*name == ' ')
                name++;
            if (*name == '\0')
                name = filename;
            else
                copy_str(filename, name, sizeof(filename));
            if (*name != '\0')
                save_file(name);
            else
                printf("? no file name\n");
            break;
        }
        case 'r':
        {
            const char *name = p;
            while (*name == ' ')
                name++;
            if (*name == '\0' || load_file(name) < 0)
            {
                if (*name == '\0')
                    printf("? file name required\n");
            }
            break;
        }
        case 'e':
        {
            const char *name = p;
            while (*name == ' ')
                name++;
            if (modified && *p != '!')
            {
                printf("? buffer modified (e! to discard)\n");
                break;
            }
            if (*name == '\0')
            {
                printf("? file name required\n");
                break;
            }
            copy_str(filename, name, sizeof(filename));
            nlines = 0;
            cur = 1;
            load_file(filename);
            break;
        }
        case '=':
            put_dec(nlines);
            putchar('\n');
            break;
        case 'q':
            if (modified && *p != '!')
            {
                printf("? buffer modified (q! to discard)\n");
                break;
            }
            return 0;
        case 'Q':
            return 0;
        case 'h':
            help();
            break;
        default:
            printf("?\n");
            break;
        }
    }
    return 0;
}
