// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <errno.h>
#include <ipc.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/*
 * user/tokentest/tokentest.c - credential tokens (Auth-A A9).
 *
 * Covers the §3.7 matrix: creation constraints (CAP_CRED_ISSUE, permitted
 * subset, SETUID/SETGID for identity changes), apply, ONE_SHOT consumption,
 * expiry, handle narrowing (restrict) and transfer over IPC, and a
 * token-spawned exec where the token's inheritable set survives K3.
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

/* A spec that keeps the current identity but carries @caps. */
static void spec_with_caps(cred_spec_t *spec, cap_t caps, cap_t inherit)
{
    cred_info_t cur;

    memset(spec, 0, sizeof(*spec));
    (void)getcred(&cur);
    spec->uid = cur.uid;
    spec->euid = cur.euid;
    spec->suid = cur.suid;
    spec->gid = cur.gid;
    spec->egid = cur.egid;
    spec->sgid = cur.sgid;
    spec->ngroups = cur.ngroups;
    for (uint32_t i = 0; i < cur.ngroups && i < NGROUPS_MAX; i++)
        spec->groups[i] = cur.groups[i];
    spec->permitted = caps;
    spec->effective = caps;
    spec->inheritable = inherit;
}

static uint64_t now_ns(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ---- creation constraints ---- */

static int case_subset_rule(void)
{
    cred_spec_t spec;
    int fd;

    /* Ask for a capability this process no longer holds. */
    CHECK(cap_drop(CAP_CHOWN, CAP_CHOWN, 0) == 0, "drop CAP_CHOWN");
    spec_with_caps(&spec, CAP_CHOWN, 0);
    fd = token_create(&spec, 0, 0);
    CHECK(fd < 0 && errno == EPERM,
          "permitted outside the issuer's set is EPERM");
    if (fd >= 0)
        close(fd);
    return failures ? 1 : 0;
}

static int case_identity_rule(void)
{
    cred_spec_t spec;
    int fd;

    CHECK(cap_drop(CAP_SETUID, CAP_SETUID, 0) == 0, "drop CAP_SETUID");
    spec_with_caps(&spec, 0, 0);
    spec.euid = spec.euid + 1;
    fd = token_create(&spec, 0, 0);
    CHECK(fd < 0 && errno == EPERM,
          "a different uid without CAP_SETUID is EPERM");
    if (fd >= 0)
        close(fd);
    return failures ? 1 : 0;
}

static int case_bad_effective(void)
{
    cred_spec_t spec;
    int fd;

    spec_with_caps(&spec, 0, 0);
    spec.effective = CAP_SETUID; /* not in permitted */
    fd = token_create(&spec, 0, 0);
    CHECK(fd < 0 && errno == EINVAL, "effective outside permitted is EINVAL");
    if (fd >= 0)
        close(fd);
    return failures ? 1 : 0;
}

/* ---- apply, ONE_SHOT, expiry ---- */

static int case_apply(void)
{
    cred_spec_t spec;
    cred_info_t info;
    int fd;

    spec_with_caps(&spec, CAP_SETUID, 0);
    fd = token_create(&spec, 0, 0);
    CHECK(fd >= 0, "token_create of a subset");
    CHECK(token_apply(fd) == 0, "token_apply");
    CHECK(getcred(&info) == 0, "getcred after apply");
    CHECK(info.cap_permitted == CAP_SETUID && info.cap_effective == CAP_SETUID,
          "the applied token replaces the whole credential");
    close(fd);
    return failures ? 1 : 0;
}

static int case_one_shot(void)
{
    cred_spec_t spec;
    int fd;

    spec_with_caps(&spec, 0, 0);
    fd = token_create(&spec, TOKEN_ONE_SHOT, 0);
    CHECK(fd >= 0, "ONE_SHOT token created");
    CHECK(token_apply(fd) == 0, "the first apply succeeds");
    CHECK(token_apply(fd) < 0 && errno == EACCES,
          "a consumed ONE_SHOT token is EACCES");
    close(fd);
    return failures ? 1 : 0;
}

static int case_expiry(void)
{
    cred_spec_t spec;
    int fd;

    spec_with_caps(&spec, 0, 0);
    fd = token_create(&spec, 0, now_ns() + 200000000ull);
    CHECK(fd >= 0, "expiring token created");
    sleep(30); /* 300 ms at the 100 Hz tick */
    CHECK(token_apply(fd) < 0 && errno == EACCES, "an expired token is EACCES");
    close(fd);
    return failures ? 1 : 0;
}

/* ---- handle narrowing and IPC transfer ---- */

static int case_restrict(void)
{
    cred_spec_t spec;
    int fd, fd2, only_apply, no_rights;

    spec_with_caps(&spec, 0, 0);
    fd = token_create(&spec, 0, 0);
    fd2 = token_create(&spec, 0, 0);
    CHECK(fd >= 0 && fd2 >= 0, "tokens for restrict");
    only_apply = cap_restrict(fd, TOKEN_ACCESS_APPLY);
    CHECK(only_apply >= 0, "restrict to TOKEN_ACCESS_APPLY");
    no_rights = cap_restrict(fd2, 0);
    CHECK(no_rights >= 0, "restrict to no rights");

    CHECK(token_apply(only_apply) == 0, "a narrowed handle still applies");
    CHECK(token_apply(no_rights) < 0 && errno == EACCES,
          "a handle without APPLY is EACCES");
    close(fd);
    close(fd2);
    close(only_apply);
    close(no_rights);
    return failures ? 1 : 0;
}

static int case_ipc_transfer(void)
{
    cred_spec_t spec;
    cred_info_t info;
    int ep = endpoint_create();
    int fd;
    int pid;
    int status = 0;

    CHECK(ep >= 0, "endpoint for token transfer");
    spec_with_caps(&spec, CAP_SETUID, 0);
    fd = token_create(&spec, TOKEN_ONE_SHOT, 0);
    CHECK(fd >= 0, "token for transfer");
    {
        const int narrowed = cap_restrict(fd, TOKEN_ACCESS_APPLY);

        CHECK(narrowed >= 0, "transfer only the APPLY right");
        pid = fork();
        if (pid == 0)
        {
            uintptr_t words[4];
            int cap = -1;
            cred_info_t child_info;

            if (recv(ep, words, &cap) < 0 || cap < 0)
                exit(1);
            if (token_apply(cap) < 0)
                exit(2);
            if (getcred(&child_info) < 0)
                exit(3);
            exit((child_info.cap_effective & CAP_SETUID) == CAP_SETUID ? 0
                                                                       : 4);
        }
        CHECK(pid > 0, "fork the receiving child");
        if (pid > 0)
        {
            CHECK(send(ep, 0, 0, 0, 0, narrowed) == 0,
                  "send transfers the token handle");
            waitpid(pid, &status, 0);
            CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
                  "the receiver applied the transferred token");
        }
        close(narrowed);
    }
    close(fd);
    close(ep);
    return failures ? 1 : 0;
}

/* ---- token spawn: apply then exec, K3 keeps P n I ---- */

static int after_exec(void)
{
    cred_info_t info;

    CHECK(getcred(&info) == 0, "getcred in the exec'd child");
    CHECK(info.cap_permitted == CAP_SETUID,
          "exec: permitted is the token's P n I");
    CHECK(info.cap_effective == CAP_SETUID, "exec: effective follows");
    CHECK(info.cap_inheritable == CAP_SETUID,
          "exec: inheritable survives");
    return failures ? 1 : 0;
}

static int case_spawn_exec(void)
{
    cred_spec_t spec;
    int fd;
    int pid;
    int status = 0;

    spec_with_caps(&spec, CAP_SETUID, CAP_SETUID);
    fd = token_create(&spec, TOKEN_ONE_SHOT, 0);
    CHECK(fd >= 0, "token for spawn");
    pid = fork();
    if (pid == 0)
    {
        char *argv[3];

        if (token_apply(fd) < 0)
            exit(1);
        close(fd);
        argv[0] = (char *)"tokentest";
        argv[1] = (char *)"after-exec";
        argv[2] = NULL;
        execve("/tokentest", argv, NULL);
        exit(2);
    }
    CHECK(pid > 0, "fork the token-spawned child");
    close(fd);
    if (pid > 0)
    {
        waitpid(pid, &status, 0);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
              "the spawned child ran with the token credential");
    }
    return failures ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "after-exec") == 0)
        return after_exec();

    printf("tokentest: credential token matrix\n");

    CHECK(run_child(case_subset_rule) == 0, "creation: permitted subset");
    CHECK(run_child(case_identity_rule) == 0, "creation: identity rule");
    CHECK(run_child(case_bad_effective) == 0, "creation: set invariants");
    CHECK(run_child(case_apply) == 0, "apply replaces the credential");
    CHECK(run_child(case_one_shot) == 0, "ONE_SHOT is consumed once");
    CHECK(run_child(case_expiry) == 0, "expiry is enforced");
    CHECK(run_child(case_restrict) == 0, "handles only narrow");
    CHECK(run_child(case_ipc_transfer) == 0, "IPC transfer preserves rights");
    CHECK(run_child(case_spawn_exec) == 0, "token spawn + exec");

    printf("tokentest: %s\n", failures ? "FAILED" : "PASSED");
    return failures ? 1 : 0;
}
