// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * tests/test_shell_jobs.c - host test for the real user/shell/jobs.c.
 *
 * The H7 job table is pure bookkeeping (exec.c does the fork/waitpid/
 * tcsetpgrp side), so it is exercised here without a pty: numbering,
 * pid/pgid/prefix lookups, the "+"/"-" selection, running/stopped
 * transitions, member exit and removal, slot reuse and status lines.
 */
#include <stdio.h>
#include <string.h>

#include "jobs.h"

static int failures;

#define CHECK(cond, what)                                                   \
    do {                                                                    \
        if (!(cond)) {                                                      \
            printf("FAIL line %d: %s\n", __LINE__, what);                   \
            failures++;                                                     \
        }                                                                   \
    } while (0)

static void test_add_find(void)
{
    int p1[1] = { 100 };
    int p2[2] = { 200, 201 };
    sh_job *a;
    sh_job *b;

    sh_jobs_init();
    a = sh_job_add(100, p1, 1, "cat file");
    b = sh_job_add(200, p2, 2, "ls | grep x");

    CHECK(a && b && a->id == 1 && b->id == 2, "ids count from 1");
    CHECK(sh_job_count() == 2, "two jobs");
    CHECK(sh_job_by_pgid(100) == a && sh_job_by_pgid(200) == b, "by pgid");
    CHECK(sh_job_by_pid(201) == b, "by member pid");
    CHECK(sh_job_by_pid(999) == 0, "unknown pid");
    CHECK(sh_job_current() == b, "newest is current");
    CHECK(sh_job_previous() == a, "next newest is previous");
    CHECK(sh_job_find(0) == b && sh_job_find("%") == b &&
              sh_job_find("%+") == b && sh_job_find("%%") == b,
          "default spec is the current job");
    CHECK(sh_job_find("%-") == a, "%- is the previous job");
    CHECK(sh_job_find("%1") == a && sh_job_find("%2") == b, "%N by id");
    CHECK(sh_job_find("%cat") == a, "%prefix matches the command");
    CHECK(sh_job_find("%?grep") == b, "%?text matches the command");
    CHECK(sh_job_find("201") == b, "a plain number matches a member pid");
    CHECK(sh_job_find("100") == a, "a plain number matches the pgid");
    CHECK(sh_job_find("%nope") == 0, "unknown prefix");
    CHECK(sh_job_find("%9") == 0, "unknown job number");
    CHECK(sh_job_find("31337") == 0, "unknown pid");
}

static void test_states(void)
{
    int p[2] = { 10, 11 };
    sh_job *j;

    sh_jobs_init();
    j = sh_job_add(10, p, 2, "sleep 1 | cat");
    CHECK(j && j->state == SH_JOB_RUNNING, "a new job runs");
    CHECK(sh_job_note(j, 10, SH_JOB_EVENT_STOP) == 1, "a stop is a change");
    CHECK(j->state == SH_JOB_STOPPED, "stopped state");
    CHECK(sh_job_note(j, 11, SH_JOB_EVENT_STOP) == 0,
          "the second group member's stop is no change");
    CHECK(sh_job_note(j, 10, SH_JOB_EVENT_CONTINUE) == 1,
          "a continue is a change");
    CHECK(j->state == SH_JOB_RUNNING, "running again");
    sh_job_set_running(j);
    CHECK(sh_job_note(j, 11, SH_JOB_EVENT_CONTINUE) == 0,
          "continue while running is no change");
    CHECK(sh_job_note(j, 10, SH_JOB_EVENT_EXIT) == 0, "one member left");
    CHECK(j->npids == 1 && sh_job_count() == 1, "the job is still alive");
    CHECK(sh_job_note(j, 11, SH_JOB_EVENT_EXIT) == 1,
          "the last member removes the job");
    CHECK(sh_job_count() == 0, "table empty");
}

static void test_format(void)
{
    int p[1] = { 42 };
    sh_job *j;
    char buf[256];

    sh_jobs_init();
    j = sh_job_add(42, p, 1, "jobtest --hold");
    CHECK(j && sh_job_format(j, buf, sizeof buf) > 0, "format a running job");
    CHECK(strstr(buf, "[1]+") != 0, "the current job is marked +");
    CHECK(strstr(buf, "Running") != 0, "the running word");
    CHECK(strstr(buf, "jobtest --hold") != 0, "the command text");
    sh_job_note(j, 42, SH_JOB_EVENT_STOP);
    CHECK(sh_job_format(j, buf, sizeof buf) > 0, "format a stopped job");
    CHECK(strstr(buf, "Stopped") != 0, "the stopped word");
    CHECK(sh_job_format(j, buf, 8) == -1, "a short buffer reports overflow");
}

static void test_full_and_reuse(void)
{
    int p[1] = { 1 };
    int n = 0;

    sh_jobs_init();
    for (int i = 0; i < SH_JOB_MAX; i++)
    {
        if (sh_job_add(i + 1, p, 1, "x"))
            n++;
    }
    CHECK(n == SH_JOB_MAX, "the table fills up");
    CHECK(sh_job_add(99, p, 1, "y") == 0, "a full table refuses a job");
    CHECK(sh_job_at(SH_JOB_MAX) == 0, "iteration ends after the last job");
    sh_job_remove(sh_job_by_pgid(5));
    CHECK(sh_job_add(99, p, 1, "y") != 0, "a freed slot is reused");
    CHECK(sh_job_by_pgid(99) != 0, "the reused job is findable");

    for (int i = 0; i < SH_JOB_MAX; i++)
        sh_job_remove(sh_job_at(0));
    {
        sh_job *j = sh_job_add(7, p, 1, "z");

        CHECK(j && j->id == 1, "numbering restarts after an empty table");
    }
}

int main(void)
{
    test_add_find();
    test_states();
    test_format();
    test_full_and_reuse();

    if (failures == 0)
    {
        printf("test_shell_jobs: all checks passed\n");
        return 0;
    }
    printf("test_shell_jobs: %d check(s) failed\n", failures);
    return 1;
}
