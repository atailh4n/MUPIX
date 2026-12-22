// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * tests/test_shell_history.c - host test for the real user/shell/history.c.
 *
 * File-backed half of the history module (plan 00 H1/H2): loading the last
 * records from the end of the file, the empty/consecutive-duplicate filter,
 * 0600 permissions, one O_APPEND write per record under a two-process race,
 * rotation past the size bound and the default $HOME path.
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "history.h"

static int failures;

#define CHECK(cond, what)                                                   \
    do {                                                                    \
        if (!(cond)) {                                                      \
            printf("FAIL line %d: %s\n", __LINE__, what);                   \
            failures++;                                                     \
        }                                                                   \
    } while (0)

static char g_base[256];

static void base_init(void)
{
    snprintf(g_base, sizeof(g_base), "/tmp/mupix_hist_%ld", (long)getpid());
}

static void file_path(char *buf, size_t cap, const char *suffix)
{
    snprintf(buf, cap, "%s%s", g_base, suffix);
}

static void cleanup_files(void)
{
    char p[300];

    file_path(p, sizeof(p), "");
    unlink(p);
    file_path(p, sizeof(p), ".1");
    unlink(p);
}

static int write_text(const char *path, const char *text, size_t len)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    size_t done = 0;

    if (fd < 0)
        return -1;
    while (done < len) {
        ssize_t w = write(fd, text + done, len - done);

        if (w <= 0) {
            close(fd);
            return -1;
        }
        done += (size_t)w;
    }
    close(fd);
    return 0;
}

static long file_size(const char *path)
{
    struct stat st;

    if (stat(path, &st) != 0)
        return -1;
    return (long)st.st_size;
}

/* Read a whole file into buf; returns bytes or -1. */
static long read_text(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY);
    ssize_t n;

    if (fd < 0)
        return -1;
    n = read(fd, buf, cap - 1);
    close(fd);
    if (n < 0)
        return -1;
    buf[n] = '\0';
    return (long)n;
}

/* The memory ring keeps the last HISTSIZE of the file's records. */
static void test_load_last_n(void)
{
    char path[300];
    char line[64];
    FILE *f;

    cleanup_files();
    file_path(path, sizeof(path), "");
    f = fopen(path, "w");
    CHECK(f != NULL, "create 300-line fixture");
    if (!f)
        return;
    for (int i = 0; i < 300; i++) {
        snprintf(line, sizeof(line), "cmd%d\n", i);
        fputs(line, f);
    }
    fclose(f);

    CHECK(history_load(path) == 0, "history_load");
    CHECK(history_count() == HISTSIZE, "ring holds HISTSIZE entries");
    CHECK(strcmp(history_get(0), "cmd299") == 0, "newest entry is last line");
    CHECK(strcmp(history_get(HISTSIZE - 1), "cmd44") == 0,
          "oldest entry is 256 lines from the end");
    CHECK(history_get(HISTSIZE) == NULL, "nothing past the ring");
}

/* More than HISTFILESIZE lines: still the last HISTSIZE in memory. */
static void test_load_many(void)
{
    char path[300];
    char line[64];
    FILE *f;

    cleanup_files();
    file_path(path, sizeof(path), "");
    f = fopen(path, "w");
    CHECK(f != NULL, "create 1500-line fixture");
    if (!f)
        return;
    for (int i = 0; i < 1500; i++) {
        snprintf(line, sizeof(line), "big%d\n", i);
        fputs(line, f);
    }
    fclose(f);

    CHECK(history_load(path) == 0, "load oversized history");
    CHECK(history_count() == HISTSIZE, "still HISTSIZE entries");
    CHECK(strcmp(history_get(0), "big1499") == 0, "newest is the file tail");
}

/*
 * The file end is read with HISTFILESIZE records, then filtered: 44
 * unique lines followed by 256 identical ones leave 45 entries.  Reading
 * only HISTSIZE records would leave a single one.
 */
static void test_load_file_window(void)
{
    char path[300];
    char line[64];
    FILE *f;

    cleanup_files();
    file_path(path, sizeof(path), "");
    f = fopen(path, "w");
    CHECK(f != NULL, "create boundary fixture");
    if (!f)
        return;
    for (int i = 0; i < 44; i++) {
        snprintf(line, sizeof(line), "uniq%d\n", i);
        fputs(line, f);
    }
    for (int i = 0; i < 256; i++)
        fputs("dup\n", f);
    fclose(f);

    CHECK(history_load(path) == 0, "load boundary history");
    CHECK(history_count() == 45, "HISTFILESIZE records read before filtering");
    CHECK(strcmp(history_get(0), "dup") == 0, "newest kept");
    CHECK(strcmp(history_get(44), "uniq0") == 0, "oldest kept");
}

/* A final line without '\n' is still a record. */
static void test_unterminated_tail(void)
{
    char path[300];

    cleanup_files();
    file_path(path, sizeof(path), "");
    CHECK(write_text(path, "one\ntwo", 7) == 0, "write unterminated fixture");
    CHECK(history_load(path) == 0, "load unterminated history");
    CHECK(history_count() == 2, "both records loaded");
    CHECK(strcmp(history_get(0), "two") == 0, "tail line kept");
    CHECK(strcmp(history_get(1), "one") == 0, "first line kept");
}

static void test_filter(void)
{
    history_clear();
    CHECK(history_add("") == 0, "empty line ignored");
    CHECK(history_add("alpha") == 1, "first alpha added");
    CHECK(history_add("alpha") == 0, "consecutive duplicate ignored");
    CHECK(history_add("") == 0, "empty line ignored again");
    CHECK(history_add("beta") == 1, "beta added");
    CHECK(history_add("alpha") == 1, "non-consecutive duplicate added");
    CHECK(history_count() == 3, "three entries");
    CHECK(strcmp(history_get(2), "alpha") == 0, "oldest is first alpha");
    CHECK(strcmp(history_get(1), "beta") == 0, "middle is beta");
    CHECK(strcmp(history_get(0), "alpha") == 0, "newest is last alpha");
}

static void test_truncate(void)
{
    char longline[HIST_LEN + 100];

    memset(longline, 'x', sizeof(longline));
    longline[sizeof(longline) - 1] = '\0';
    history_clear();
    CHECK(history_add(longline) == 1, "long line added");
    CHECK(strlen(history_get(0)) == HIST_LEN - 1, "long line truncated");
}

/* A fresh history file is created 0600. */
static void test_mode_0600(void)
{
    char path[300];
    struct stat st;
    mode_t old = umask(0);

    cleanup_files();
    file_path(path, sizeof(path), "");
    CHECK(history_load(path) == 0, "missing file is not an error");
    CHECK(history_add("secret") == 1, "add one entry");
    CHECK(history_save() == 0, "save creates the file");
    CHECK(stat(path, &st) == 0, "stat the history file");
    CHECK((st.st_mode & 0777) == 0600, "history file mode is 0600");
    umask(old);
}

/* Records are appended whole, one line each, no duplicates. */
static void test_append_format(void)
{
    char path[300];
    char buf[64];

    cleanup_files();
    file_path(path, sizeof(path), "");
    CHECK(history_load(path) == 0, "load empty");
    CHECK(history_add("first") == 1, "add first");
    CHECK(history_add("first") == 0, "duplicate filtered");
    CHECK(history_add("second") == 1, "add second");
    CHECK(history_save() == 0, "save");
    CHECK(read_text(path, buf, sizeof(buf)) >= 0, "read back");
    CHECK(strcmp(buf, "first\nsecond\n") == 0, "one line per record");
}

/* Loading then saving only appends the new records. */
static void test_save_after_load(void)
{
    char path[300];
    char buf[64];

    cleanup_files();
    file_path(path, sizeof(path), "");
    CHECK(write_text(path, "old\n", 4) == 0, "seed file");
    CHECK(history_load(path) == 0, "load seed");
    CHECK(history_add("new") == 1, "add new");
    CHECK(history_save() == 0, "save new");
    CHECK(read_text(path, buf, sizeof(buf)) >= 0, "read back");
    CHECK(strcmp(buf, "old\nnew\n") == 0, "loaded records are not rewritten");
}

/* Past HIST_FILE_MAX the file moves to .1 and a fresh one starts. */
static void test_rotation(void)
{
    char path[300];
    char rot[300];
    char line[128];
    FILE *f;
    long old_size;

    cleanup_files();
    file_path(path, sizeof(path), "");
    file_path(rot, sizeof(rot), ".1");

    f = fopen(path, "w");
    CHECK(f != NULL, "create oversized fixture");
    if (!f)
        return;
    for (int i = 0; i < 10486; i++) {
        snprintf(line, sizeof(line), "line%05d ", i);
        fputs(line, f);
        for (int k = (int)strlen(line); k < 99; k++)
            fputc('.', f);
        fputc('\n', f);
    }
    fclose(f);

    old_size = file_size(path);
    CHECK(old_size > HIST_FILE_MAX, "fixture exceeds the size bound");
    CHECK(history_load(path) == 0, "load oversized history");
    CHECK(history_add("after-rotate") == 1, "add after load");
    CHECK(history_save() == 0, "save rotates");
    CHECK(file_size(rot) == old_size, "rotated file keeps the old records");
    CHECK(file_size(path) == (long)strlen("after-rotate\n"),
          "fresh file holds only the new record");
}

/* Two processes appending at once: every record survives whole. */
static void race_child(const char *path, char tag)
{
    char line[32];

    history_load(path);
    for (int i = 0; i < 200; i++) {
        snprintf(line, sizeof(line), "%c%03d", tag, i);
        history_add(line);
        if (history_save() != 0)
            _exit(1);
    }
    _exit(0);
}

static void test_append_race(void)
{
    char path[300];
    char line[64];
    int seen_a[200] = {0};
    int seen_b[200] = {0};
    int total = 0;
    pid_t p1;
    pid_t p2;
    int st;
    FILE *f;

    cleanup_files();
    file_path(path, sizeof(path), "");

    p1 = fork();
    if (p1 == 0)
        race_child(path, 'A');
    p2 = fork();
    if (p2 == 0)
        race_child(path, 'B');
    CHECK(p1 > 0 && p2 > 0, "fork the two writers");
    if (p1 > 0) {
        waitpid(p1, &st, 0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "writer A succeeded");
    }
    if (p2 > 0) {
        waitpid(p2, &st, 0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "writer B succeeded");
    }

    f = fopen(path, "r");
    CHECK(f != NULL, "race file exists");
    if (!f)
        return;
    while (fgets(line, sizeof(line), f)) {
        int idx = -1;

        if (line[0] == 'A' && sscanf(line + 1, "%d", &idx) == 1 &&
            idx >= 0 && idx < 200)
            seen_a[idx]++;
        else if (line[0] == 'B' && sscanf(line + 1, "%d", &idx) == 1 &&
                 idx >= 0 && idx < 200)
            seen_b[idx]++;
        total++;
    }
    fclose(f);

    CHECK(total == 400, "both writers' records are present");
    for (int i = 0; i < 200; i++) {
        CHECK(seen_a[i] == 1, "writer A record exactly once");
        CHECK(seen_b[i] == 1, "writer B record exactly once");
    }
}

static void test_memory_only(void)
{
    history_clear();
    CHECK(history_load(NULL) == 0, "NULL path is memory-only");
    CHECK(history_add("mem") == 1, "add in memory");
    CHECK(history_save() == 0, "save without a file is a no-op");
    CHECK(history_count() == 1, "entry still in memory");
}

static void test_path(void)
{
    char buf[64];

    CHECK(history_path(buf, sizeof(buf), "/home/u") == 0 &&
              strcmp(buf, "/home/u/.mupix_history") == 0,
          "path under HOME");
    CHECK(history_path(buf, sizeof(buf), NULL) == 0 &&
              strcmp(buf, "/.mupix_history") == 0,
          "fallback without HOME");
    CHECK(history_path(buf, sizeof(buf), "") == 0 &&
              strcmp(buf, "/.mupix_history") == 0,
          "fallback for empty HOME");
    CHECK(history_path(buf, sizeof(buf), "/") == 0 &&
              strcmp(buf, "/.mupix_history") == 0,
          "root HOME has no double slash");
    CHECK(history_path(buf, 8, "/home/user") == -1, "short buffer rejected");
}

int main(void)
{
    base_init();

    test_load_last_n();
    test_load_many();
    test_load_file_window();
    test_unterminated_tail();
    test_filter();
    test_truncate();
    test_mode_0600();
    test_append_format();
    test_save_after_load();
    test_rotation();
    test_append_race();
    test_memory_only();
    test_path();

    cleanup_files();
    history_clear();

    if (failures == 0) {
        printf("test_shell_history: all checks passed\n");
        return 0;
    }
    printf("test_shell_history: %d check(s) failed\n", failures);
    return 1;
}
