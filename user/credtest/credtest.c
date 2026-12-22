// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/*
 * user/credtest/credtest.c - credential and handle attenuation matrix.
 *
 * Auth-A A6 (handles only narrow) and A8 (identity, chmod/chown, ACL):
 *
 *   - getcred agrees with the individual getters and getgroups,
 *   - setuid/seteuid/setgid/setegid follow the POSIX rule table with and
 *     without CAP_SETUID/CAP_SETGID,
 *   - exec drops capabilities to P n I (and only there),
 *   - restrict/dup/fork/IPC transfer/exec never widen a handle grant,
 *   - chmod/chown/ACL need ownership or the matching capability,
 *   - chown clears S_ISUID/S_ISGID on a regular file.
 *
 * Each privileged case runs in a forked child: a credential change is
 * copy-on-write, so the child's cap_drop never leaks into the next case.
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

static unsigned parse_u32(const char *s)
{
    unsigned v = 0;

    if (!s)
        return 0;
    while (*s >= '0' && *s <= '9')
        v = v * 10u + (unsigned)(*s++ - '0');
    return v;
}

static void put_u32(char *buf, unsigned v)
{
    char tmp[12];
    int n = 0;

    do
    {
        tmp[n++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v > 0);
    for (int i = 0; i < n; i++)
        buf[i] = tmp[n - 1 - i];
    buf[n] = '\0';
}

/* Run @fn in a child; returns 0 when it reported success. */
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
/* Exec modes                                                          */
/* ------------------------------------------------------------------ */

static int after_exec_none(void)
{
    cred_info_t info;

    if (getcred(&info) < 0)
        return 1;
    CHECK(info.cap_effective == 0, "exec: P' = P n I drops every capability");
    CHECK(info.cap_permitted == 0, "exec: permitted set is P n I");
    CHECK(info.cap_inheritable == 0, "exec: inheritable set stays I");
    return failures ? 1 : 0;
}

static int after_exec_setuid(void)
{
    cred_info_t info;

    if (getcred(&info) < 0)
        return 1;
    CHECK(info.cap_effective == CAP_SETUID,
          "exec: inheritable CAP_SETUID survives as P n I");
    CHECK(setuid(1234) == 0, "exec: the surviving CAP_SETUID still works");
    return failures ? 1 : 0;
}

/* The passed fd must stay READ-only across exec. */
static int after_exec_fd(int fd)
{
    char c = 0;

    CHECK(write(fd, "x", 1) < 0, "exec: a restricted handle stays restricted");
    CHECK(read(fd, &c, 1) == 1 && c == 'z',
          "exec: the surviving handle keeps its readable right");
    return failures ? 1 : 0;
}

static int after_exec(int argc, char **argv)
{
    /* argv = { "credtest", "after-exec", mode[, fd] } */
    if (argc > 2 && strcmp(argv[2], "exec-none") == 0)
        return after_exec_none();
    if (argc > 2 && strcmp(argv[2], "exec-setuid") == 0)
        return after_exec_setuid();
    if (argc > 3 && strcmp(argv[2], "exec-fd") == 0)
        return after_exec_fd((int)parse_u32(argv[3]));
    return 1;
}

/* ------------------------------------------------------------------ */
/* Child cases                                                         */
/* ------------------------------------------------------------------ */

static int case_groups(void)
{
    gid_t in[3] = { 7, 3, 3 };
    gid_t out[NGROUPS_MAX];

    CHECK(setgroups(3, in) == 0, "setgroups with CAP_SETGID succeeds");
    CHECK(getgroups(NGROUPS_MAX, out) == 2, "groups are deduplicated");
    CHECK(out[0] == 3 && out[1] == 7, "groups are sorted ascending");
    CHECK(setgroups(NGROUPS_MAX + 1, in) < 0 && errno == EINVAL,
          "setgroups beyond NGROUPS_MAX is EINVAL");
    CHECK(setgroups(0, NULL) == 0, "setgroups(0) clears the list");
    return failures ? 1 : 0;
}

static int case_setuid_with_cap(void)
{
    CHECK(setuid(1234) == 0, "CAP_SETUID allows setuid(1234)");
    CHECK(getuid() == 1234 && geteuid() == 1234,
          "setuid moves the real and effective ids");
    CHECK(setuid(0) == 0,
          "the capability (not the uid) decides: setuid(0) still works");
    return failures ? 1 : 0;
}

static int case_setuid_without_cap(void)
{
    CHECK(cap_drop(CAP_SETUID, CAP_SETUID, 0) == 0,
          "cap_drop removes CAP_SETUID");
    CHECK(setuid(1234) < 0 && errno == EPERM,
          "setuid to a foreign id without CAP_SETUID is EPERM");
    CHECK(seteuid(getuid()) == 0, "seteuid to the real id is allowed");
    CHECK(seteuid(4321) < 0 && errno == EPERM,
          "seteuid to a foreign id is EPERM");
    return failures ? 1 : 0;
}

static int case_setgid_without_cap(void)
{
    CHECK(cap_drop(CAP_SETGID, CAP_SETGID, 0) == 0,
          "cap_drop removes CAP_SETGID");
    CHECK(setgid(1234) < 0 && errno == EPERM,
          "setgid to a foreign id without CAP_SETGID is EPERM");
    CHECK(setgroups(1, (const gid_t[]){ 5 }) < 0 && errno == EPERM,
          "setgroups without CAP_SETGID is EPERM");
    return failures ? 1 : 0;
}

static int case_exec_none(void)
{
    char *args[] = { "credtest", "after-exec", "exec-none", NULL };

    /* Drop everything from permitted first: exec keeps P n I. */
    cap_drop(CAP_ALL_AUTH_A, CAP_ALL_AUTH_A, 0);
    execve("/credtest", args, NULL);
    return 1;
}

static int case_exec_setuid(void)
{
    char *args[] = { "credtest", "after-exec", "exec-setuid", NULL };

    CHECK(cap_set_inheritable(CAP_SETUID) == 0,
          "cap_set_inheritable narrows to CAP_SETUID");
    execve("/credtest", args, NULL);
    return 1;
}

/* Lossless: dup keeps the grant, a mask can never add a bit back. */
static int case_handle_narrowing(void)
{
    int fds[2];
    int ro;
    int dup_ro;
    int all_ro;
    char c = 0;

    if (pipe2(fds, 0) < 0)
        return 1;

    ro = cap_restrict(fds[0], ACCESS_READ);
    CHECK(ro >= 0, "restrict(read end, READ) succeeds");
    dup_ro = dup(ro);
    CHECK(dup_ro >= 0, "dup preserves the restricted handle");
    all_ro = cap_restrict(ro, ACCESS_ALL);
    CHECK(all_ro >= 0, "restrict with a wider mask succeeds");

    CHECK(write(fds[1], "z", 1) == 1, "write end accepts a byte");
    CHECK(write(ro, "x", 1) < 0,
          "a READ-restricted handle cannot write");
    CHECK(write(dup_ro, "x", 1) < 0,
          "a dup of it cannot write either");
    CHECK(write(all_ro, "x", 1) < 0,
          "restrict never widens: ACCESS_ALL keeps the old grant");
    CHECK(read(all_ro, &c, 1) == 1 && c == 'z',
          "the narrowed handle can still read");

    close(ro);
    close(dup_ro);
    close(all_ro);
    close(fds[0]);
    close(fds[1]);
    return failures ? 1 : 0;
}

/* fork shares the handle table state; the grant is identical. */
static int case_fork_handle(void)
{
    int fds[2];
    int ro;
    int pid;
    int status = 0;

    if (pipe2(fds, 0) < 0)
        return 1;
    ro = cap_restrict(fds[0], ACCESS_READ);
    if (ro < 0)
        return 1;

    pid = fork();
    if (pid == 0)
        exit(write(ro, "x", 1) < 0 ? 0 : 1);
    if (pid < 0)
        return 1;
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "fork preserves the attenuated handle");
    close(ro);
    close(fds[0]);
    close(fds[1]);
    return failures ? 1 : 0;
}

/* IPC transfer copies the sender's grant, never the object's full rights. */
static int case_ipc_transfer(void)
{
    int ep = endpoint_create();
    int fds[2];
    int ro;
    int pid;
    int status = 0;

    if (ep < 0 || pipe2(fds, 0) < 0)
        return 1;
    ro = cap_restrict(fds[0], ACCESS_READ);
    if (ro < 0)
        return 1;

    pid = fork();
    if (pid == 0)
    {
        /* Child sends the attenuated read end to the parent. */
        exit(send(ep, 0, 0, 0, 0, ro) == 0 ? 0 : 1);
    }
    if (pid < 0)
        return 1;

    {
        uintptr_t words[4];
        int got = -1;
        char c = 0;

        CHECK(recv(ep, words, &got) == 0, "recv takes the transferred handle");
        CHECK(got >= 0, "the transferred capability arrived");
        CHECK(write(fds[1], "z", 1) == 1, "write end accepts a byte");
        if (got >= 0)
        {
            CHECK(write(got, "x", 1) < 0,
                  "IPC transfer keeps the READ-only attenuation");
            CHECK(read(got, &c, 1) == 1 && c == 'z',
                  "the transferred handle can still read");
            close(got);
        }
    }

    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "the sender reports a successful transfer");
    close(ro);
    close(fds[0]);
    close(fds[1]);
    close(ep);
    return failures ? 1 : 0;
}

/* A restricted descriptor survives exec with the same grant. */
static int case_exec_handle(void)
{
    int fds[2];
    int ro;
    int pid;
    int status = 0;
    char fd_s[12];

    if (pipe2(fds, 0) < 0)
        return 1;
    ro = cap_restrict(fds[0], ACCESS_READ);
    if (ro < 0)
        return 1;
    if (write(fds[1], "z", 1) != 1)
        return 1;
    close(fds[1]);

    put_u32(fd_s, (unsigned)ro);
    pid = fork();
    if (pid == 0)
    {
        char *args[] = { "credtest", "after-exec", "exec-fd", fd_s, NULL };

        execve("/credtest", args, NULL);
        exit(1);
    }
    close(ro);
    close(fds[0]);
    if (pid < 0)
        return 1;
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "exec keeps the handle and its attenuation");
    return failures ? 1 : 0;
}

/* chmod/chown/ACL: ownership or the capability, never a uid of zero. */
static int case_metadata(void)
{
    struct mupix_stat st;
    acl_info_t acl;

    if (stat("/credtest", &st) < 0)
        return 1;
    const unsigned original = st.mode;

    CHECK(chmod("/credtest", 0640) == 0, "the owner may chmod");
    CHECK(stat("/credtest", &st) == 0 && (st.mode & 0777) == 0640,
          "the new mode is visible");

    CHECK(acl_get_file("/credtest", &acl) == 0, "acl_get_file succeeds");
    CHECK(acl.n == 3, "an ACL-less file yields three entries");

    /*
     * Add a named user entry after USER_OBJ and a MASK before OTHER, in
     * the canonical order USER_OBJ, USER, GROUP_OBJ, MASK, OTHER.
     */
    for (uint32_t i = acl.n; i > 1; i--)
        acl.e[i] = acl.e[i - 1];
    acl.e[1].tag = ACL_USER;
    acl.e[1].perm = ACL_READ;
    acl.e[1].qual = 1234;
    acl.n++;
    for (uint32_t i = acl.n; i > acl.n - 1; i--)
        acl.e[i] = acl.e[i - 1];
    acl.e[acl.n - 1].tag = ACL_MASK;
    acl.e[acl.n - 1].perm = ACL_READ | ACL_WRITE;
    acl.e[acl.n - 1].qual = 0;
    acl.n++;
    CHECK(acl_set_file("/credtest", &acl) == 0, "acl_set_file succeeds");
    {
        acl_info_t back;
        int named = 0;

        CHECK(acl_get_file("/credtest", &back) == 0, "acl_get_file reads it back");
        for (uint32_t i = 0; i < back.n; i++)
            if (back.e[i].tag == ACL_USER && back.e[i].qual == 1234)
                named = 1;
        CHECK(named, "the named user entry persisted");
    }
    CHECK(acl_delete_file("/credtest") == 0, "acl_delete_file succeeds");

    /* chown requires CAP_CHOWN even for the owner. */
    CHECK(chown("/credtest", 0, 0) == 0, "CAP_CHOWN allows chown");
    CHECK(chmod("/credtest", 04755) == 0, "the owner sets S_ISUID");
    CHECK(chown("/credtest", 0, 0) == 0, "a chown call succeeds");
    CHECK(stat("/credtest", &st) == 0 && (st.mode & 06000) == 0,
          "chown clears S_ISUID/S_ISGID");

    CHECK(chmod("/credtest", original) == 0, "the original mode is restored");
    return failures ? 1 : 0;
}

static int case_metadata_without_cap(void)
{
    CHECK(cap_drop(CAP_FOWNER | CAP_CHOWN, CAP_FOWNER | CAP_CHOWN, 0) == 0,
          "cap_drop removes CAP_FOWNER and CAP_CHOWN");
    /* A real uid change: a no-op chown needs no capability. */
    CHECK(chown("/credtest", 1234, 0) < 0 && errno == EPERM,
          "chown without CAP_CHOWN is EPERM");
    return failures ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* Main                                                                */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    cred_info_t info;
    gid_t groups[NGROUPS_MAX];

    if (argc > 1 && strcmp(argv[1], "after-exec") == 0)
        return after_exec(argc, argv);

    printf("credtest: uid=%u euid=%u gid=%u egid=%u\n",
           (unsigned)getuid(), (unsigned)geteuid(),
           (unsigned)getgid(), (unsigned)getegid());

    /* ---- identity snapshot ---- */
    CHECK(getcred(&info) == 0, "getcred succeeds");
    CHECK(info.uid == getuid() && info.euid == geteuid(),
          "getcred agrees with getuid/geteuid");
    CHECK(info.gid == getgid() && info.egid == getegid(),
          "getcred agrees with getgid/getegid");
    {
        const int n = getgroups(0, NULL);

        CHECK(n >= 0 && (uint32_t)n == info.ngroups,
              "getgroups(0) matches the snapshot count");
        CHECK(n <= 0 || getgroups(n, groups) == n,
              "getgroups fills the list");
    }
    CHECK(getgroups(1, groups) < 0 || info.ngroups <= 1,
          "a short group list is refused");

    /* ---- privilege transitions (isolated children) ---- */
    CHECK(run_child(case_groups) == 0, "groups: setgroups/getgroups matrix");
    CHECK(run_child(case_setuid_with_cap) == 0,
          "setuid: CAP_SETUID matrix");
    CHECK(run_child(case_setuid_without_cap) == 0,
          "setuid: POSIX rule table without CAP_SETUID");
    CHECK(run_child(case_setgid_without_cap) == 0,
          "setgid: POSIX rule table without CAP_SETGID");
    CHECK(run_child(case_exec_none) == 0, "exec: empty inheritable drops all");
    CHECK(run_child(case_exec_setuid) == 0,
          "exec: inheritable CAP_SETUID survives");

    /* ---- handle attenuation (A6) ---- */
    CHECK(run_child(case_handle_narrowing) == 0,
          "handles: restrict/dup only narrow");
    CHECK(run_child(case_fork_handle) == 0, "handles: fork preserves");
    CHECK(run_child(case_ipc_transfer) == 0, "handles: IPC transfer preserves");
    CHECK(run_child(case_exec_handle) == 0, "handles: exec preserves");

    /* ---- metadata (A8) ---- */
    CHECK(run_child(case_metadata) == 0, "metadata: chmod/chown/ACL matrix");
    CHECK(run_child(case_metadata_without_cap) == 0,
          "metadata: capability is required");

    printf("credtest: %s\n", failures ? "FAILED" : "PASSED");
    return failures ? 1 : 0;
}
