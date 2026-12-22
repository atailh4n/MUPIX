// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side tests for credentials (kernel/security/cred.c) and the kstat
 * counter interface (kernel/utility/kstat.c), Auth-A A2.
 *
 * The real sources are compiled (see scripts/run_tests.sh) with a
 * quarantining allocator: kfree() records the block instead of returning it
 * to the host, so a double put reads poisoned memory and is caught by the
 * cred bug hook instead of crashing.  Exercises the refcount memory model,
 * copy-on-write, group ordering/dedup, capability invariants, concurrent
 * get/put without a leak, double put detection and process commit/current
 * snapshot wiring.
 */

#include <cred.h>

#include <kernel/kstat.h>
#include <kernel/process.h>

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Test harness                                                        */
/* ------------------------------------------------------------------ */

static int tests_passed = 0;
static int tests_failed = 0;

#define TEST_ASSERT(cond, msg) \
    do { \
        if (cond) { \
            printf("  PASS: %s\n", msg); \
            tests_passed++; \
        } else { \
            printf("  FAIL: %s\n", msg); \
            tests_failed++; \
        } \
    } while (0)

#define TEST_ASSERT_EQ(actual, expected, msg) \
    do { \
        long long a_ = (long long)(actual); \
        long long e_ = (long long)(expected); \
        if (a_ == e_) { \
            printf("  PASS: %s\n", msg); \
            tests_passed++; \
        } else { \
            printf("  FAIL: %s (got %lld, expected %lld)\n", msg, a_, e_); \
            tests_failed++; \
        } \
    } while (0)

/* ------------------------------------------------------------------ */
/* Kernel symbols required by cred.c                                   */
/* ------------------------------------------------------------------ */

static size_t alloc_blocks;
static size_t free_blocks;

/* kfree() keeps the block readable so a double put hits the poison. */
#define QUARANTINE_MAX 4096
static void *quarantine[QUARANTINE_MAX];
static size_t quarantine_count;

void *kmalloc(size_t size)
{
    size_t *block = malloc(sizeof(size_t) + size);

    if (!block)
        return NULL;

    *block = size;
    alloc_blocks++;
    return block + 1;
}

void kfree(void *ptr)
{
    if (!ptr)
        return;

    free_blocks++;
    if (quarantine_count < QUARANTINE_MAX)
        quarantine[quarantine_count++] = (size_t *)ptr - 1;
}

void panic(const char *msg)
{
    fprintf(stderr, "unexpected kernel panic: %s\n", msg ? msg : "(null)");
    abort();
}

static process_t test_proc;

process_t *current_proc(void)
{
    return &test_proc;
}

static const char *bug_reason;

static void capture_bug(const char *reason)
{
    bug_reason = reason;
}

/* ------------------------------------------------------------------ */
/* Tests                                                              */
/* ------------------------------------------------------------------ */

static void test_refcount(void)
{
    printf("refcount:\n");

    const int64_t baseline = kstat_read(KSTAT_CRED_LIVE);
    cred_t *c = cred_alloc_initial();

    TEST_ASSERT(c != NULL, "cred_alloc_initial returns an object");
    if (!c)
        return;
    TEST_ASSERT_EQ(c->refcnt, 1, "new cred starts with one reference");
    TEST_ASSERT_EQ(kstat_read(KSTAT_CRED_LIVE), baseline + 1,
                   "cred_live counts the new cred");

    TEST_ASSERT(cred_get(c) == c, "cred_get returns the same cred");
    TEST_ASSERT_EQ(c->refcnt, 2, "cred_get adds one reference");

    cred_put(c);
    TEST_ASSERT_EQ(c->refcnt, 1, "cred_put drops one reference");
    TEST_ASSERT_EQ(kstat_read(KSTAT_CRED_LIVE), baseline + 1,
                   "cred_live keeps a referenced cred");

    cred_put(c);
    TEST_ASSERT_EQ(kstat_read(KSTAT_CRED_LIVE), baseline,
                   "cred_live returns to the baseline after the last put");
    TEST_ASSERT(alloc_blocks == free_blocks,
                "allocator blocks balance after free");
}

static void test_cow(void)
{
    printf("copy-on-write:\n");

    cred_t *c = cred_alloc_initial();

    TEST_ASSERT(c != NULL, "original cred allocated");
    if (!c)
        return;
    c->uid = 10;
    c->euid = 11;
    c->suid = 12;
    c->gid = 20;
    c->egid = 21;
    c->sgid = 22;

    cred_t *copy = cred_prepare(c);

    TEST_ASSERT(copy != NULL && copy != c, "cred_prepare returns a new cred");
    if (!copy) {
        cred_put(c);
        return;
    }
    TEST_ASSERT_EQ(copy->refcnt, 1, "prepared cred has a private reference");
    TEST_ASSERT_EQ(c->refcnt, 1, "original keeps its reference");

    copy->uid = 30;
    copy->euid = 31;
    copy->cap_permitted = 0xFu;
    copy->cap_effective = 0xFu;

    TEST_ASSERT_EQ(c->uid, 10, "mutating the copy leaves the original uid");
    TEST_ASSERT_EQ(c->euid, 11, "mutating the copy leaves the original euid");
    TEST_ASSERT_EQ(c->cap_permitted, 0, "original capabilities unchanged");
    TEST_ASSERT_EQ(copy->uid, 30, "copy carries the new value");

    cred_put(copy);
    cred_put(c);

    TEST_ASSERT_EQ(kstat_read(KSTAT_CRED_LIVE), 0,
                   "both creds released after COW");
}

static void test_groups(void)
{
    printf("supplementary groups:\n");

    cred_t *c = cred_alloc_initial();
    const gid_t input[] = {100, 5, 100, 33, 5};

    TEST_ASSERT(c != NULL, "cred allocated");
    if (!c)
        return;

    TEST_ASSERT_EQ(cred_set_groups(c, input, 5), 0, "set_groups accepts 5");
    TEST_ASSERT_EQ(c->ngroups, 3, "duplicates are removed");
    TEST_ASSERT_EQ(c->groups[0], 5, "groups are sorted: first");
    TEST_ASSERT_EQ(c->groups[1], 33, "groups are sorted: second");
    TEST_ASSERT_EQ(c->groups[2], 100, "groups are sorted: third");
    TEST_ASSERT(cred_in_group(c, 33), "in_group finds a member");
    TEST_ASSERT(!cred_in_group(c, 34), "in_group rejects a non-member");

    gid_t many[NGROUPS_MAX + 1] = {0};
    TEST_ASSERT_EQ(cred_set_groups(c, many, NGROUPS_MAX + 1), -22,
                   "too many groups is -EINVAL");
    TEST_ASSERT_EQ(c->ngroups, 3, "rejected update leaves groups intact");

    TEST_ASSERT_EQ(cred_set_groups(c, NULL, 0), 0, "empty group set accepted");
    TEST_ASSERT_EQ(c->ngroups, 0, "empty group set clears the list");

    cred_put(c);
}

static void test_caps(void)
{
    printf("capabilities:\n");

    cred_t *c = cred_alloc_initial();

    TEST_ASSERT(c != NULL, "cred allocated");
    if (!c)
        return;

    cred_set_caps(c, 0xFu, 0xFFu, 0x3u);
    TEST_ASSERT_EQ(c->cap_permitted, 0xFu, "permitted stored");
    TEST_ASSERT_EQ(c->cap_effective, 0xFu,
                   "effective is intersected with permitted");
    TEST_ASSERT_EQ(c->cap_inheritable, 0x3u,
                   "inheritable is intersected with permitted");

    TEST_ASSERT(cred_has_cap(c, 1u), "single effective capability found");
    TEST_ASSERT(cred_has_cap(c, 1u | 8u), "all bits of a mask must be set");
    TEST_ASSERT(!cred_has_cap(c, 1u | 16u), "missing bit rejects the mask");
    TEST_ASSERT(!cred_has_cap(c, 0), "a zero mask is not a capability");

    cred_t *narrow = cred_prepare(c);
    if (narrow) {
        cred_set_caps(narrow, 1u, 1u, 0);
        TEST_ASSERT(cred_dominated_by(narrow, c),
                    "narrow cred is dominated by the wider one");
        TEST_ASSERT(!cred_dominated_by(c, narrow),
                    "the wider cred is not dominated by the narrow one");
        cred_put(narrow);
    }

    cred_put(c);
}

/* ------------------------------------------------------------------ */
/* Concurrent get/put stress                                          */
/* ------------------------------------------------------------------ */

#define STRESS_THREADS 8
#define STRESS_ITERS 20000

static cred_t *stress_cred;
static int stress_go;

static void *stress_worker(void *arg)
{
    (void)arg;
    while (!__atomic_load_n(&stress_go, __ATOMIC_ACQUIRE))
        ;
    for (int i = 0; i < STRESS_ITERS; i++) {
        cred_t *c = cred_get(stress_cred);
        if (c)
            cred_put(c);
    }
    return NULL;
}

static void test_concurrent(void)
{
    printf("concurrent get/put:\n");

    const int64_t baseline = kstat_read(KSTAT_CRED_LIVE);
    pthread_t threads[STRESS_THREADS];

    stress_cred = cred_alloc_initial();
    TEST_ASSERT(stress_cred != NULL, "shared cred allocated");
    if (!stress_cred)
        return;

    __atomic_store_n(&stress_go, 0, __ATOMIC_RELAXED);
    for (int i = 0; i < STRESS_THREADS; i++)
        TEST_ASSERT_EQ(pthread_create(&threads[i], NULL, stress_worker, NULL),
                       0, "stress thread started");
    __atomic_store_n(&stress_go, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < STRESS_THREADS; i++)
        pthread_join(threads[i], NULL);

    TEST_ASSERT_EQ(stress_cred->refcnt, 1,
                   "concurrent get/put leaves exactly the owner reference");
    cred_put(stress_cred);
    stress_cred = NULL;
    TEST_ASSERT_EQ(kstat_read(KSTAT_CRED_LIVE), baseline,
                   "no cred leaked by the stress run");
}

static void test_double_put(void)
{
    printf("double put detection:\n");

    bug_reason = NULL;
    cred_set_bug_hook(capture_bug);

    cred_t *c = cred_alloc_initial();

    TEST_ASSERT(c != NULL, "cred allocated");
    if (!c)
        return;

    cred_put(c);
    TEST_ASSERT_EQ(kstat_read(KSTAT_CRED_LIVE), 0,
                   "first put releases the cred");

    cred_put(c); /* poisoned: must be reported, not freed again */
    TEST_ASSERT(bug_reason != NULL, "double put calls the bug hook");
    TEST_ASSERT(bug_reason &&
                    strstr(bug_reason, "double put") != NULL,
                "bug hook reports a double put");
    TEST_ASSERT_EQ(kstat_read(KSTAT_CRED_LIVE), 0,
                   "double put does not change cred_live");

    cred_set_bug_hook(NULL);
}

static void test_process_wiring(void)
{
    printf("process wiring:\n");

    test_proc.cred = cred_alloc_initial();
    TEST_ASSERT(test_proc.cred != NULL, "process cred allocated");
    if (!test_proc.cred)
        return;

    cred_t *snapshot = cred_current_get();
    TEST_ASSERT(snapshot == test_proc.cred, "current get returns the process cred");
    TEST_ASSERT_EQ(snapshot ? snapshot->refcnt : 0, 2,
                   "current get takes a reference");
    cred_put(snapshot);

    cred_t *next = cred_prepare(test_proc.cred);
    TEST_ASSERT(next != NULL, "next cred prepared");
    if (next) {
        next->euid = 7;
        next->egid = 8;
        cred_commit(&test_proc, next);
        TEST_ASSERT(test_proc.cred == next, "commit installs the new cred");
        TEST_ASSERT_EQ(test_proc.cred->euid, 7, "the new euid is published");
        TEST_ASSERT_EQ(test_proc.cred->egid, 8, "the new egid is published");
        TEST_ASSERT_EQ(next->refcnt, 1, "process owns the committed reference");
    }

    cred_put(test_proc.cred);
    test_proc.cred = NULL;
    TEST_ASSERT_EQ(kstat_read(KSTAT_CRED_LIVE), 0, "no cred left after commit");
}

/* ------------------------------------------------------------------ */
/* A3: capability numbering, set algebra and the exec transition      */
/* ------------------------------------------------------------------ */

static void test_cap_vocabulary(void)
{
    printf("capability vocabulary:\n");

    TEST_ASSERT_EQ(CAP_DAC_OVERRIDE, 1ull << 0, "CAP_DAC_OVERRIDE is bit 0");
    TEST_ASSERT_EQ(CAP_DAC_READ_SEARCH, 1ull << 1, "CAP_DAC_READ_SEARCH is bit 1");
    TEST_ASSERT_EQ(CAP_FOWNER, 1ull << 2, "CAP_FOWNER is bit 2");
    TEST_ASSERT_EQ(CAP_CHOWN, 1ull << 3, "CAP_CHOWN is bit 3");
    TEST_ASSERT_EQ(CAP_SETUID, 1ull << 4, "CAP_SETUID is bit 4");
    TEST_ASSERT_EQ(CAP_SETGID, 1ull << 5, "CAP_SETGID is bit 5");
    TEST_ASSERT_EQ(CAP_CRED_ISSUE, 1ull << 6, "CAP_CRED_ISSUE is bit 6");
    TEST_ASSERT_EQ(CAP_DEVICE_CLAIM, 1ull << 7, "CAP_DEVICE_CLAIM is bit 7");
    TEST_ASSERT_EQ(CAP_IPC_OWNER, 1ull << 8, "CAP_IPC_OWNER is bit 8");
    TEST_ASSERT_EQ(CAP_KILL, 1ull << 10, "CAP_KILL is bit 10");
    TEST_ASSERT_EQ(CAP_SYSLOG, 1ull << 11, "CAP_SYSLOG is bit 11");
    TEST_ASSERT_EQ(CAP_SYSTEM_SHUTDOWN, 1ull << 12,
                   "CAP_SYSTEM_SHUTDOWN is bit 12");
    TEST_ASSERT_EQ(CAP_SERVICE_CONTROL, 1ull << 13,
                   "CAP_SERVICE_CONTROL is bit 13");
    TEST_ASSERT_EQ(CAP_DRIVER_CONTROL, 1ull << 14,
                   "CAP_DRIVER_CONTROL is bit 14");
    TEST_ASSERT_EQ(CAP_LAST_CAP, 14, "CAP_LAST_CAP is the highest defined bit");
    TEST_ASSERT_EQ(CAP_MOUNT, 1ull << 9,
                   "CAP_MOUNT is bit 9 (Auth-A numbering)");
    TEST_ASSERT_EQ(CAP_ALL_AUTH_A & (1ull << 9), 1ull << 9,
                   "CAP_MOUNT is part of the full set");
    TEST_ASSERT_EQ(CAP_ALL_AUTH_A & (1ull << 15), 0,
                   "nothing above CAP_LAST_CAP is defined");
}

static void test_cap_algebra(void)
{
    printf("capability set algebra:\n");

    const cap_t a = CAP_SETUID | CAP_KILL | CAP_SYSLOG;
    const cap_t b = CAP_KILL | CAP_CHOWN;

    TEST_ASSERT_EQ(cap_intersect(a, b), CAP_KILL, "intersection keeps shared bits");
    TEST_ASSERT_EQ(cap_clear(a, CAP_KILL), CAP_SETUID | CAP_SYSLOG,
                   "drop removes only the named bits");
    TEST_ASSERT_EQ(cap_clear(a, 0), a, "dropping nothing is a no-op");
    TEST_ASSERT(cap_has_all(a, CAP_SETUID | CAP_KILL),
                "has_all finds a held mask");
    TEST_ASSERT(!cap_has_all(a, CAP_SETUID | CAP_CHOWN),
                "has_all rejects a partly held mask");
    TEST_ASSERT(cap_has_all(a, 0), "an empty mask is vacuously held");

    cap_exec_state_t next = cap_exec_transition(a, CAP_KILL);
    TEST_ASSERT_EQ(next.permitted, CAP_KILL, "exec: P' = P n I");
    TEST_ASSERT_EQ(next.effective, CAP_KILL, "exec: E' = P'");
    TEST_ASSERT_EQ(next.inheritable, CAP_KILL, "exec: I' = I");

    next = cap_exec_transition(a, 0);
    TEST_ASSERT_EQ(next.permitted, 0, "exec with empty I drops every capability");
    TEST_ASSERT_EQ(next.effective, 0, "exec with empty I clears effective");
}

static void test_cap_drop(void)
{
    printf("capability drop operations:\n");

    cred_t *c = cred_alloc_initial();

    TEST_ASSERT(c != NULL, "cred allocated");
    if (!c)
        return;

    cred_set_caps(c, CAP_ALL_AUTH_A, CAP_ALL_AUTH_A,
                  CAP_SETUID | CAP_KILL);

    TEST_ASSERT_EQ(cred_cap_drop(c, CAP_CHOWN, CAP_SYSLOG, CAP_KILL), 0,
                   "cap_drop accepts masks");
    TEST_ASSERT(!cred_has_cap(c, CAP_SYSLOG), "effective mask bit removed");
    TEST_ASSERT_EQ(c->cap_permitted & CAP_CHOWN, 0, "permitted mask bit removed");
    TEST_ASSERT_EQ(c->cap_inheritable, CAP_SETUID,
                   "inheritable mask bit removed");

    TEST_ASSERT_EQ(cred_cap_set_inheritable(c, CAP_SETUID | CAP_KILL), 0,
                   "set_inheritable replaces within permitted");
    TEST_ASSERT_EQ(c->cap_inheritable, CAP_SETUID | CAP_KILL,
                   "set_inheritable can raise within permitted");
    TEST_ASSERT_EQ(cred_cap_set_inheritable(c, CAP_CHOWN), 0,
                   "set_inheritable with a non-permitted bit");
    TEST_ASSERT_EQ(c->cap_inheritable, 0,
                   "a bit outside permitted is never inheritable");

    cred_put(c);
}

static cred_t *exec_cred(uid_t uid, gid_t gid, cap_t permitted,
                         cap_t effective, cap_t inheritable)
{
    cred_t *c = cred_alloc_initial();

    if (!c)
        return NULL;
    c->uid = c->euid = c->suid = uid;
    c->gid = c->egid = c->sgid = gid;
    cred_set_caps(c, permitted, effective, inheritable);
    return c;
}

static void test_exec_matrix(void)
{
    printf("exec transition matrix:\n");

    const cap_t p = CAP_SETUID | CAP_KILL | CAP_SYSLOG;
    const cap_t i = CAP_KILL | CAP_SYSLOG;

    cred_t *old = exec_cred(1000, 1000, p, p, i);
    TEST_ASSERT(old != NULL, "pre-exec cred");
    if (!old)
        return;

    /* Ordinary file: capabilities transition, identities untouched. */
    cred_t *next = cred_exec_prepare(old, 2000, 3000, 0755u, 0);
    TEST_ASSERT(next != NULL, "exec cred prepared");
    if (next) {
        TEST_ASSERT_EQ(next->cap_permitted, i, "P' = P n I");
        TEST_ASSERT_EQ(next->cap_effective, i, "E' = P'");
        TEST_ASSERT_EQ(next->cap_inheritable, i, "I' = I");
        TEST_ASSERT_EQ(next->uid, 1000, "real uid unchanged");
        TEST_ASSERT_EQ(next->euid, 1000, "euid unchanged without set-uid bit");
        TEST_ASSERT_EQ(next->suid, 1000, "suid unchanged");
        TEST_ASSERT_EQ(next->egid, 1000, "egid unchanged without set-gid bit");
        cred_put(next);
    }

    /* Set-uid bit: euid and suid become the file owner. */
    next = cred_exec_prepare(old, 2000, 3000, MUPIX_MODE_SETUID | 0755u, 0);
    if (next) {
        TEST_ASSERT_EQ(next->euid, 2000, "set-uid moves euid");
        TEST_ASSERT_EQ(next->suid, 2000, "set-uid moves suid");
        TEST_ASSERT_EQ(next->uid, 1000, "set-uid leaves the real uid");
        TEST_ASSERT_EQ(next->egid, 1000, "set-uid leaves the gids");
        TEST_ASSERT_EQ(next->cap_effective, i, "set-uid does not change caps");
        cred_put(next);
    }

    /* Set-gid bit: egid and sgid become the file group. */
    next = cred_exec_prepare(old, 2000, 3000, MUPIX_MODE_SETGID | 0755u, 0);
    if (next) {
        TEST_ASSERT_EQ(next->egid, 3000, "set-gid moves egid");
        TEST_ASSERT_EQ(next->sgid, 3000, "set-gid moves sgid");
        TEST_ASSERT_EQ(next->gid, 1000, "set-gid leaves the real gid");
        TEST_ASSERT_EQ(next->euid, 1000, "set-gid leaves the uids");
        cred_put(next);
    }

    /* Both bits at once. */
    next = cred_exec_prepare(old, 2000, 3000,
                             MUPIX_MODE_SETUID | MUPIX_MODE_SETGID | 0755u, 0);
    if (next) {
        TEST_ASSERT_EQ(next->euid, 2000, "both: euid");
        TEST_ASSERT_EQ(next->egid, 3000, "both: egid");
        cred_put(next);
    }

    /* MS_NOSUID ignores both bits. */
    next = cred_exec_prepare(old, 2000, 3000,
                             MUPIX_MODE_SETUID | MUPIX_MODE_SETGID | 0755u,
                             MS_NOSUID);
    if (next) {
        TEST_ASSERT_EQ(next->euid, 1000, "nosuid: euid unchanged");
        TEST_ASSERT_EQ(next->suid, 1000, "nosuid: suid unchanged");
        TEST_ASSERT_EQ(next->egid, 1000, "nosuid: egid unchanged");
        TEST_ASSERT_EQ(next->sgid, 1000, "nosuid: sgid unchanged");
        TEST_ASSERT_EQ(next->cap_permitted, i, "nosuid: caps still transition");
        cred_put(next);
    }

    /* Empty inheritable set: every capability is dropped, ids still change. */
    cred_t *no_inherit = exec_cred(1000, 1000, CAP_ALL_AUTH_A,
                                  CAP_ALL_AUTH_A, 0);
    if (no_inherit) {
        next = cred_exec_prepare(no_inherit, 2000, 3000,
                                 MUPIX_MODE_SETUID | 0755u, 0);
        if (next) {
            TEST_ASSERT_EQ(next->cap_permitted, 0, "empty I: permitted is empty");
            TEST_ASSERT_EQ(next->cap_effective, 0, "empty I: effective is empty");
            TEST_ASSERT_EQ(next->cap_inheritable, 0, "empty I: inheritable stays empty");
            TEST_ASSERT_EQ(next->euid, 2000, "empty I still applies set-uid");
            cred_put(next);
        }
        cred_put(no_inherit);
    }

    cred_put(old);
}

int main(void)
{
    printf("cred / kstat host tests\n");
    printf("=======================\n");

    TEST_ASSERT_EQ(kstat_read(KSTAT_ACL_LIVE), 0,
                   "acl_live starts at zero (no ACL objects yet)");
    TEST_ASSERT_EQ(kstat_read(KSTAT_TOKEN_LIVE), 0,
                   "token_live starts at zero (no tokens yet)");
    TEST_ASSERT(strcmp(kstat_name(KSTAT_CRED_LIVE), "cred_live") == 0,
                "kstat names are stable");

    test_refcount();
    test_cow();
    test_groups();
    test_caps();
    test_cap_vocabulary();
    test_cap_algebra();
    test_cap_drop();
    test_exec_matrix();
    test_concurrent();
    test_double_put();
    test_process_wiring();

    for (size_t i = 0; i < quarantine_count; i++)
        free(quarantine[i]);

    printf("\n%d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed == 0 ? 0 : 1;
}
