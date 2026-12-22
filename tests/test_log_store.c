// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * Host test for logd file storage (plan 00 L4/L7/L8).
 *
 * Compiles the real user/logd/logd_store.c against the host's POSIX layer
 * and a scratch directory: attach/detach, the durable sequence cursor
 * across re-attach, 4 x 1 MiB rotation with .1..3 names, and degradation
 * when the attached descriptor is not a directory.  The guest test
 * (logstoretest) covers the IPC path, disk-full and logd restart.
 */
#include "logd_store.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* The store runs against a scratch directory from mkdtemp(), so rotation and
 * cursor recovery are exercised on a real filesystem. */

static int passed;
static int failed;

#define CHECK(cond, msg)                                                       \
    do                                                                         \
    {                                                                          \
        if (cond)                                                              \
        {                                                                      \
            printf("  ok   %s\n", msg);                                        \
            passed++;                                                          \
        }                                                                      \
        else                                                                   \
        {                                                                      \
            printf("  FAIL %s\n", msg);                                        \
            failed++;                                                          \
        }                                                                      \
    } while (0)

static void make_record(log_hdr_t *hdr, uint64_t seq, const char *msg)
{
    memset(hdr, 0, sizeof(*hdr));
    hdr->seq = seq;
    hdr->mono_ns = seq * 1000000u;
    hdr->pid = 42;
    hdr->severity = LOG_SEV_INFO;
    hdr->component_len = 4;
    memcpy(hdr->component, "test", 4);
    hdr->msg_len = (uint16_t)strlen(msg);
}

static int record(logd_store_t *st, uint64_t seq, const char *msg)
{
    log_hdr_t hdr;

    make_record(&hdr, seq, msg);
    return logd_store_record(st, &hdr, msg);
}

static long file_size(const char *path)
{
    int fd = open(path, O_RDONLY);
    char c;
    long n = 0;

    if (fd < 0)
        return -1;
    while (read(fd, &c, 1) == 1)
        n++;
    close(fd);
    return n;
}

static void read_text(const char *path, char *dst, size_t cap)
{
    int fd = open(path, O_RDONLY);
    ssize_t n;
    size_t used = 0;

    dst[0] = '\0';
    if (fd < 0)
        return;
    while (used + 1 < cap && (n = read(fd, dst + used, cap - used - 1)) > 0)
        used += (size_t)n;
    dst[used] = '\0';
    close(fd);
}

static void seed(const char *path, size_t total)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    char pattern[512];
    size_t done = 0;

    memset(pattern, 's', sizeof(pattern));
    if (fd < 0)
        return;
    while (done < total)
    {
        size_t chunk = total - done > sizeof(pattern) ? sizeof(pattern)
                                                     : total - done;
        ssize_t n = write(fd, pattern, chunk);
        if (n <= 0)
            break;
        done += (size_t)n;
    }
    close(fd);
}

int main(void)
{
    char tmpl[] = "/tmp/mupix-logstore.XXXXXX";
    const char *dir = mkdtemp(tmpl);
    char path[512];
    char text[4096];
    logd_store_t st;

    if (!dir)
    {
        printf("logstore: cannot create a scratch directory\n");
        return 1;
    }
    printf("MUPIX logd storage tests (%s)\n", dir);

    logd_store_init(&st);
    const int dfd = open(dir, O_RDONLY | O_DIRECTORY);
    CHECK(dfd >= 0, "open the storage directory");
    CHECK(logd_store_attach(&st, dfd, 100, 0xABCDEF) == 0, "attach");
    CHECK(!logd_store_degraded(&st), "attached store is healthy");

    snprintf(path, sizeof(path), "%s/messages", dir);
    CHECK(record(&st, 1, "first-record") == 0, "store one record");
    read_text(path, text, sizeof(text));
    CHECK(strstr(text, "first-record") != NULL, "record text is in messages");
    CHECK(st.last_seq == 1, "cursor advanced to the record");

    logd_store_detach(&st);
    CHECK(logd_store_degraded(&st), "detached store is degraded");
    const long size_after = file_size(path);
    CHECK(record(&st, 2, "detached-record") < 0, "no write after detach");
    CHECK(file_size(path) == size_after, "messages did not grow after detach");

    /* Re-attach: the cursor survives, so a replayed ring record is skipped. */
    const int dfd2 = open(dir, O_RDONLY | O_DIRECTORY);
    CHECK(logd_store_attach(&st, dfd2, 100, 0xABCDEF) == 0, "re-attach");
    CHECK(st.last_seq == 1, "cursor restored from messages.seq");
    CHECK(record(&st, 1, "first-record") == 0, "old sequence is skipped");

    /* Rotation: fill the current file, then store one more record. */
    logd_store_detach(&st);
    seed(path, 1024 * 1024 - 16);
    const int dfd3 = open(dir, O_RDONLY | O_DIRECTORY);
    CHECK(logd_store_attach(&st, dfd3, 100, 0xABCDEF) == 0,
          "attach for rotation");
    CHECK(record(&st, 3, "after-rotation") == 0, "record after the limit");

    snprintf(path, sizeof(path), "%s/messages.1", dir);
    CHECK(file_size(path) > 1000 * 1000, "messages.1 holds the old data");
    snprintf(path, sizeof(path), "%s/messages", dir);
    CHECK(file_size(path) < 1024 * 1024, "current messages restarted");

    /* Two more fills push the set through .2 and .3, never a .4. */
    for (int i = 0; i < 2; i++)
    {
        logd_store_detach(&st);
        seed(path, 1024 * 1024 - 16);
        const int fd = open(dir, O_RDONLY | O_DIRECTORY);
        CHECK(logd_store_attach(&st, fd, 100, 0xABCDEF) == 0, "attach again");
        CHECK(record(&st, (uint64_t)(4 + i), "rotate-more") == 0,
              "record rotates again");
    }
    snprintf(path, sizeof(path), "%s/messages.3", dir);
    CHECK(file_size(path) > 0, "messages.3 exists");
    snprintf(path, sizeof(path), "%s/messages.4", dir);
    CHECK(file_size(path) < 0, "there is no messages.4");
    logd_store_detach(&st);

    /* A non-directory descriptor is accepted but degraded, never fatal. */
    snprintf(path, sizeof(path), "%s/messages", dir);
    const int reg = open(path, O_RDONLY);
    CHECK(reg >= 0, "open a regular file");
    CHECK(logd_store_attach(&st, reg, 100, 0xABCDEF) == 0,
          "attach of a non-directory returns");
    CHECK(logd_store_degraded(&st), "non-directory attach is degraded");
    logd_store_detach(&st);

    /* A different boot tag invalidates the cursor. */
    const int dfd4 = open(dir, O_RDONLY | O_DIRECTORY);
    CHECK(logd_store_attach(&st, dfd4, 100, 0x123456) == 0, "attach new boot");
    CHECK(st.last_seq == 0, "cursor from another boot is ignored");
    logd_store_detach(&st);

    printf("logstore: %d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
