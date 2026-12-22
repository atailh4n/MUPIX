// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <device.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/*
 * user/captest/captest.c - capability present/absent per operation.
 *
 * For every capability with a locally testable enforcement point the test
 * runs the operation twice, each in a forked child:
 *
 *   - with the capability (inherited from init): the operation succeeds,
 *   - after cap_drop() removes it: the documented errno (EPERM for a
 *     capability decision, EACCES for a DAC decision).
 *
 * A fork shares the cred reference; cap_drop commits a copy-on-write cred,
 * so a child's drop never affects the next case.  CAP_CRED_ISSUE (token),
 * CAP_IPC_OWNER (no user-visible call), CAP_SERVICE_CONTROL and
 * CAP_DRIVER_CONTROL (services) and CAP_SYSTEM_SHUTDOWN (would power the
 * machine off) have no local non-destructive operation here.
 */

static int failures;

#define CHECK(cond, msg)                                                      \
    do                                                                        \
    {                                                                         \
        if (cond)                                                             \
            printf("  PASS: %s\n", msg);                                       \
        else                                                                  \
        {                                                                     \
            printf("  FAIL: %s\n", msg);                                       \
            failures++;                                                       \
        }                                                                     \
    } while (0)

static int run_child(int (*fn)(void))
{
    const int pid = fork();
    int status = 0;

    if (pid == 0)
        exit(fn());
    if (pid < 0)
        return -1;
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : 1;
}

/* ------------------------------------------------------------------ */
/* One case per capability                                             */
/* ------------------------------------------------------------------ */

/* A 0000 regular file is unreadable through DAC; the override caps bypass. */
static int case_dac_override(void)
{
    int fd;

    CHECK(chmod("/credtest", 0) == 0, "setup: mode 0000");
    fd = open("/credtest", O_RDONLY);
    CHECK(fd >= 0, "CAP_DAC_OVERRIDE: open of a 0000 file succeeds");
    if (fd >= 0)
        close(fd);

    CHECK(cap_drop(CAP_DAC_OVERRIDE, CAP_DAC_OVERRIDE, 0) == 0,
          "cap_drop removes CAP_DAC_OVERRIDE");
    fd = open("/credtest", O_RDONLY);
    CHECK(fd >= 0, "CAP_DAC_READ_SEARCH alone still allows the read");
    if (fd >= 0)
        close(fd);
    CHECK(cap_drop(CAP_DAC_READ_SEARCH, CAP_DAC_READ_SEARCH, 0) == 0,
          "cap_drop removes CAP_DAC_READ_SEARCH");
    fd = open("/credtest", O_RDONLY);
    CHECK(fd < 0 && errno == EACCES,
          "without either override the same open is EACCES");
    CHECK(chmod("/credtest", 0755) == 0, "restore: mode 0755");
    return failures ? 1 : 0;
}

/* READ_SEARCH grants R on a file and R+X on a directory. */
static int case_dac_read_search(void)
{
    int fd;

    CHECK(chmod("/credtest", 0) == 0, "setup: mode 0000");
    CHECK(cap_drop(CAP_DAC_OVERRIDE, CAP_DAC_OVERRIDE, 0) == 0,
          "drop CAP_DAC_OVERRIDE, keep CAP_DAC_READ_SEARCH");
    fd = open("/credtest", O_RDONLY);
    CHECK(fd >= 0, "CAP_DAC_READ_SEARCH: read open succeeds");
    if (fd >= 0)
        close(fd);

    CHECK(cap_drop(CAP_DAC_READ_SEARCH, CAP_DAC_READ_SEARCH, 0) == 0,
          "cap_drop removes CAP_DAC_READ_SEARCH too");
    fd = open("/credtest", O_RDONLY);
    CHECK(fd < 0 && errno == EACCES, "without both caps the open is EACCES");
    CHECK(chmod("/credtest", 0755) == 0, "restore: mode 0755");
    return failures ? 1 : 0;
}

/* The file is owned by 1234 during this case (the parent set it up). */
static int case_fowner(void)
{
    CHECK(chmod("/credtest", 0644) == 0, "CAP_FOWNER: chmod of a foreign file");
    CHECK(cap_drop(CAP_FOWNER, CAP_FOWNER, 0) == 0,
          "cap_drop removes CAP_FOWNER");
    CHECK(chmod("/credtest", 0600) < 0 && errno == EPERM,
          "without it chmod of a foreign file is EPERM");
    return failures ? 1 : 0;
}

static int case_chown(void)
{
    CHECK(chown("/credtest", 1234, 0) == 0, "CAP_CHOWN: chown(1234)");
    CHECK(cap_drop(CAP_CHOWN, CAP_CHOWN, 0) == 0,
          "cap_drop removes CAP_CHOWN");
    CHECK(chown("/credtest", 0, 0) < 0 && errno == EPERM,
          "without it chown is EPERM");
    return failures ? 1 : 0;
}

static int case_setuid(void)
{
    CHECK(setuid(1234) == 0, "CAP_SETUID: setuid(1234)");
    CHECK(cap_drop(CAP_SETUID, CAP_SETUID, 0) == 0,
          "cap_drop removes CAP_SETUID");
    CHECK(setuid(0) < 0 && errno == EPERM,
          "without it setuid(0) is EPERM");
    return failures ? 1 : 0;
}

static int case_setgid(void)
{
    CHECK(setgid(1234) == 0, "CAP_SETGID: setgid(1234)");
    CHECK(cap_drop(CAP_SETGID, CAP_SETGID, 0) == 0,
          "cap_drop removes CAP_SETGID");
    CHECK(setgid(0) < 0 && errno == EPERM,
          "without it setgid(0) is EPERM");
    return failures ? 1 : 0;
}

static int case_device_claim(void)
{
    const int fd = dma_create(4096);

    CHECK(fd >= 0, "CAP_DEVICE_CLAIM: dma_create succeeds");
    if (fd >= 0)
        close(fd);
    CHECK(cap_drop(CAP_DEVICE_CLAIM, CAP_DEVICE_CLAIM, 0) == 0,
          "cap_drop removes CAP_DEVICE_CLAIM");
    CHECK(dma_create(4096) < 0 && errno == EPERM,
          "without it dma_create is EPERM");
    return failures ? 1 : 0;
}

static int case_syslog(void)
{
    char buf[128];

    CHECK(dmesg(buf, sizeof(buf), NULL) >= 0,
          "CAP_SYSLOG: dmesg succeeds");
    CHECK(cap_drop(CAP_SYSLOG, CAP_SYSLOG, 0) == 0,
          "cap_drop removes CAP_SYSLOG");
    CHECK(dmesg(buf, sizeof(buf), NULL) < 0 && errno == EPERM,
          "without it dmesg is EPERM");
    return failures ? 1 : 0;
}

/* CAP_KILL signals a process of another identity. */
static int fork_victim(int sync[2], int *pid_out)
{
    const int pid = fork();

    if (pid == 0)
    {
        char ready = 'r';

        close(sync[0]);
        /* Give the victim its own identity, then tell the parent. */
        if (setuid(1234) < 0)
            exit(1);
        (void)write(sync[1], &ready, 1);
        close(sync[1]);
        sleep(50);
        exit(0);
    }
    if (pid < 0)
        return -1;
    close(sync[1]);
    {
        char ready = 0;

        (void)read(sync[0], &ready, 1);
        close(sync[0]);
        if (ready != 'r')
            return -1;
    }
    *pid_out = pid;
    return 0;
}

static int case_kill(void)
{
    int sync[2];
    int victim = -1;
    int status = 0;

    /* With CAP_KILL: the foreign victim is signalled. */
    if (pipe2(sync, 0) < 0 || fork_victim(sync, &victim) < 0)
        return 1;
    CHECK(kill(victim, 0) == 0, "CAP_KILL: signalling a foreign process");
    CHECK(kill(victim, 9) == 0, "CAP_KILL: the signal is delivered");
    waitpid(victim, &status, 0);

    /* Without it: the POSIX identity rule refuses the same call. */
    if (pipe2(sync, 0) < 0 || fork_victim(sync, &victim) < 0)
        return 1;
    CHECK(cap_drop(CAP_KILL, CAP_KILL, 0) == 0,
          "cap_drop removes CAP_KILL");
    CHECK(kill(victim, 0) < 0 && errno == EPERM,
          "without it kill of a foreign process is EPERM");
    waitpid(victim, &status, 0);
    return failures ? 1 : 0;
}

/* cap_drop only removes: a zero mask is a no-op, masks cannot add. */
static int case_drop_algebra(void)
{
    cred_info_t before, after;

    if (getcred(&before) < 0)
        return 1;
    CHECK(cap_drop(0, 0, 0) == 0, "cap_drop(0,0,0) succeeds");
    if (getcred(&after) < 0)
        return 1;
    CHECK(after.cap_permitted == before.cap_permitted &&
          after.cap_effective == before.cap_effective,
          "a zero mask changes nothing");
    CHECK(cap_drop(CAP_ALL_AUTH_A, CAP_ALL_AUTH_A, CAP_ALL_AUTH_A) == 0,
          "cap_drop(all,all,all) succeeds");
    if (getcred(&after) < 0)
        return 1;
    CHECK(after.cap_permitted == 0 && after.cap_effective == 0 &&
          after.cap_inheritable == 0,
          "everything is gone and nothing can be added back");
    return failures ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* Main                                                                */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    cred_info_t info;

    (void)argc;
    (void)argv;

    printf("captest: capability enforcement matrix\n");

    CHECK(getcred(&info) == 0, "getcred succeeds");
    CHECK((info.cap_effective & CAP_ALL_AUTH_A) == CAP_ALL_AUTH_A,
          "the boot credential starts with every Auth-A capability");

    CHECK(run_child(case_dac_override) == 0, "CAP_DAC_OVERRIDE");
    CHECK(run_child(case_dac_read_search) == 0, "CAP_DAC_READ_SEARCH");

    /* Foreign-owned file for the FOWNER case; the parent restores it. */
    if (chown("/credtest", 1234, 0) == 0)
    {
        CHECK(run_child(case_fowner) == 0, "CAP_FOWNER");
        chown("/credtest", 0, 0);
        chmod("/credtest", 0755);
    }
    else
    {
        CHECK(0, "CAP_FOWNER: setup chown failed");
    }

    CHECK(run_child(case_chown) == 0, "CAP_CHOWN");
    CHECK(run_child(case_setuid) == 0, "CAP_SETUID");
    CHECK(run_child(case_setgid) == 0, "CAP_SETGID");
    CHECK(run_child(case_device_claim) == 0, "CAP_DEVICE_CLAIM");
    CHECK(run_child(case_syslog) == 0, "CAP_SYSLOG");
    CHECK(run_child(case_kill) == 0, "CAP_KILL");
    CHECK(run_child(case_drop_algebra) == 0, "cap_drop algebra");

    printf("captest: %s\n", failures ? "FAILED" : "PASSED");
    return failures ? 1 : 0;
}
