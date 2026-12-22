// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host tests for object security and ACLs (Auth-A A4).
 *
 * Compiles the real libc/src/security.c with MUPIX_KERNEL so the acl_live
 * kstat counter is exercised, plus kernel/utility/kstat.c.  The host
 * allocator below stands in for kmalloc/kfree.  Covers ACL validation,
 * canonical editing, mode synchronization, copy-on-write and the
 * object_security_t reference ownership rules.
 */

#include <security.h>

#include <errno-num.h>
#include <kernel/kstat.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Test harness and the kernel symbols security.c needs                */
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

static size_t alloc_blocks;
static size_t free_blocks;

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
    free((size_t *)ptr - 1);
}

/* ------------------------------------------------------------------ */
/* Helpers                                                            */
/* ------------------------------------------------------------------ */

static acl_t *make_mode_acl(unsigned user, unsigned group, unsigned other)
{
    acl_t *acl = acl_alloc();

    if (!acl)
        return NULL;
    acl_set_entry(acl, ACL_USER_OBJ, 0, (uint8_t)user);
    acl_set_entry(acl, ACL_GROUP_OBJ, 0, (uint8_t)group);
    acl_set_entry(acl, ACL_OTHER, 0, (uint8_t)other);
    return acl;
}

static acl_t *make_extended_acl(void)
{
    acl_t *acl = acl_alloc();

    if (!acl)
        return NULL;
    acl_set_entry(acl, ACL_USER_OBJ, 0, 6);
    acl_set_entry(acl, ACL_USER, 1000, 4);
    acl_set_entry(acl, ACL_GROUP_OBJ, 0, 4);
    acl_set_entry(acl, ACL_GROUP, 2000, 2);
    acl_set_entry(acl, ACL_MASK, 0, 4);
    acl_set_entry(acl, ACL_OTHER, 0, 0);
    return acl;
}

/* ------------------------------------------------------------------ */
/* Tests                                                              */
/* ------------------------------------------------------------------ */

static void test_refcount(void)
{
    printf("acl references:\n");

    const int64_t baseline = kstat_read(KSTAT_ACL_LIVE);
    acl_t *acl = acl_alloc();

    TEST_ASSERT(acl != NULL, "acl_alloc returns an object");
    if (!acl)
        return;
    TEST_ASSERT_EQ(acl->refcnt, 1, "a new ACL has one reference");
    TEST_ASSERT_EQ(acl->n, 0, "a new ACL is empty");
    TEST_ASSERT_EQ(kstat_read(KSTAT_ACL_LIVE), baseline + 1,
                   "acl_live counts the new ACL");

    TEST_ASSERT(acl_get(acl) == acl, "acl_get returns the same ACL");
    TEST_ASSERT_EQ(acl->refcnt, 2, "acl_get adds a reference");
    acl_put(acl);
    TEST_ASSERT_EQ(acl->refcnt, 1, "acl_put drops one reference");
    acl_put(acl);
    TEST_ASSERT_EQ(kstat_read(KSTAT_ACL_LIVE), baseline,
                   "acl_live returns to the baseline");
    TEST_ASSERT_EQ(alloc_blocks, free_blocks, "allocator blocks balance");
}

static void test_validation(void)
{
    printf("acl_validate:\n");

    acl_t *acl = make_mode_acl(6, 4, 4);
    TEST_ASSERT(acl != NULL, "three-entry ACL allocated");
    if (!acl)
        return;
    TEST_ASSERT_EQ(acl_validate(acl), 0, "USER_OBJ/GROUP_OBJ/OTHER is valid");

    acl_delete_entry(acl, ACL_OTHER, 0);
    TEST_ASSERT_EQ(acl_validate(acl), -EINVAL, "missing OTHER is invalid");

    acl_set_entry(acl, ACL_OTHER, 0, 4);
    acl_set_entry(acl, ACL_USER, 1000, 4);
    TEST_ASSERT_EQ(acl_validate(acl), -EINVAL,
                   "a named USER without MASK is invalid");

    acl_set_entry(acl, ACL_MASK, 0, 7);
    TEST_ASSERT_EQ(acl_validate(acl), 0, "a named USER with MASK is valid");

    acl_delete_entry(acl, ACL_USER, 1000);
    TEST_ASSERT_EQ(acl_validate(acl), 0,
                   "a MASK without named entries is permitted");
    acl_put(acl);

    /*
     * A duplicate named entry: counts are otherwise valid (one USER_OBJ,
     * GROUP_OBJ, MASK, OTHER and a named entry), order stays canonical, so
     * only the duplicate check can reject it.
     */
    acl = acl_alloc();
    acl_set_entry(acl, ACL_USER_OBJ, 0, 6);
    acl_set_entry(acl, ACL_USER, 1000, 4);
    acl_set_entry(acl, ACL_GROUP_OBJ, 0, 4);
    acl_set_entry(acl, ACL_MASK, 0, 4);
    acl_set_entry(acl, ACL_OTHER, 0, 4);
    for (int i = acl->n; i > 2; i--)
        acl->e[i] = acl->e[i - 1];
    acl->e[2] = acl->e[1];
    acl->n++;
    TEST_ASSERT_EQ(acl_validate(acl), -EINVAL, "a duplicate entry is invalid");
    acl_put(acl);

    acl = make_extended_acl();
    TEST_ASSERT_EQ(acl_validate(acl), 0, "the extended ACL is valid");
    if (acl) {
        /* Force an out-of-order entry behind the validator's back. */
        acl_entry_t saved = acl->e[0];
        acl->e[0] = acl->e[5];
        acl->e[5] = saved;
        TEST_ASSERT_EQ(acl_validate(acl), -EINVAL,
                       "non-canonical order is invalid");
        acl_put(acl);
    }

    acl = make_mode_acl(6, 4, 4);
    if (acl) {
        acl->e[0].perm = 8;
        TEST_ASSERT_EQ(acl_validate(acl), -EINVAL,
                       "a permission bit outside rwx is invalid");
        acl->e[0].tag = 0x40;
        TEST_ASSERT_EQ(acl_validate(acl), -EINVAL, "an unknown tag is invalid");
        acl_put(acl);
    }
}

static void test_editing(void)
{
    printf("acl editing:\n");

    acl_t *acl = acl_alloc();

    TEST_ASSERT(acl != NULL, "ACL allocated");
    if (!acl)
        return;

    TEST_ASSERT_EQ(acl_set_entry(acl, ACL_OTHER, 0, 4), 0, "insert OTHER");
    TEST_ASSERT_EQ(acl_set_entry(acl, ACL_USER_OBJ, 0, 6), 0,
                   "insert USER_OBJ after OTHER");
    TEST_ASSERT_EQ(acl_set_entry(acl, ACL_GROUP_OBJ, 0, 2), 0,
                   "insert GROUP_OBJ");
    TEST_ASSERT_EQ(acl->e[0].tag, ACL_USER_OBJ, "canonical order: USER_OBJ");
    TEST_ASSERT_EQ(acl->e[1].tag, ACL_GROUP_OBJ, "canonical order: GROUP_OBJ");
    TEST_ASSERT_EQ(acl->e[2].tag, ACL_OTHER, "canonical order: OTHER");

    TEST_ASSERT_EQ(acl_set_entry(acl, ACL_USER, 2000, 4), 0,
                   "insert USER 2000");
    TEST_ASSERT_EQ(acl_set_entry(acl, ACL_USER, 1000, 4), 0,
                   "insert USER 1000");
    TEST_ASSERT_EQ(acl->e[1].qual, 1000, "named users sort by qualifier");
    TEST_ASSERT_EQ(acl->e[2].qual, 2000, "named users sort by qualifier");

    TEST_ASSERT_EQ(acl_set_entry(acl, ACL_USER, 1000, 2), 0,
                   "replacing an entry is allowed");
    TEST_ASSERT_EQ(acl->n, 5, "replace does not grow the ACL");

    TEST_ASSERT_EQ(acl_set_entry(acl, 0x40, 0, 4), -EINVAL,
                   "an unknown tag is rejected");
    TEST_ASSERT_EQ(acl_set_entry(acl, ACL_MASK, 1, 4), -EINVAL,
                   "a qualifier on MASK is rejected");
    TEST_ASSERT_EQ(acl_set_entry(acl, ACL_MASK, 0, 8), -EINVAL,
                   "a bad permission is rejected");

    TEST_ASSERT_EQ(acl_delete_entry(acl, ACL_USER, 1000), 0,
                   "delete an existing entry");
    TEST_ASSERT_EQ(acl_delete_entry(acl, ACL_USER, 1000), -ENOENT,
                   "deleting a missing entry is -ENOENT");

    while (acl->n < ACL_MAX_ENTRIES)
    {
        if (acl_set_entry(acl, ACL_GROUP, 10000u + acl->n, 1) < 0)
            break;
    }
    TEST_ASSERT_EQ(acl->n, ACL_MAX_ENTRIES, "the ACL fills to the maximum");
    TEST_ASSERT_EQ(acl_set_entry(acl, ACL_GROUP, 999999, 1), -ENOSPC,
                   "a full ACL reports -ENOSPC");

    acl_put(acl);
}

static void test_mode_sync(void)
{
    printf("mode synchronization:\n");

    acl_t *acl = make_mode_acl(6, 4, 1);
    TEST_ASSERT(acl != NULL, "mode ACL allocated");
    if (!acl)
        return;
    TEST_ASSERT_EQ(acl_to_mode(acl), 0641,
                   "owner/group/other map to mode bits");
    TEST_ASSERT_EQ(acl_mode_sync(acl, 04755), 04641,
                   "mode sync keeps the special bits");

    acl_set_entry(acl, ACL_MASK, 0, 2);
    TEST_ASSERT_EQ(acl_to_mode(acl), 0621,
                   "MASK overrides GROUP_OBJ in the mode");
    acl_put(acl);

    acl = acl_alloc();
    TEST_ASSERT_EQ(acl_to_mode(acl), 0, "an empty ACL implies mode 0");
    acl_put(acl);
}

static void test_from_mode(void)
{
    printf("acl_from_mode:\n");

    acl_t *acl = NULL;

    TEST_ASSERT_EQ(acl_from_mode(0754, &acl), 0, "from_mode succeeds");
    TEST_ASSERT(acl != NULL, "from_mode returns an ACL");
    if (!acl)
        return;
    TEST_ASSERT_EQ(acl->n, 3, "mode ACL has three entries");
    TEST_ASSERT_EQ(acl_validate(acl), 0, "mode ACL is valid");
    TEST_ASSERT_EQ(acl_to_mode(acl), 0754, "mode round-trips");
    acl_put(acl);
}

static void test_cow(void)
{
    printf("copy-on-write:\n");

    const int64_t baseline = kstat_read(KSTAT_ACL_LIVE);
    acl_t *published = make_extended_acl();

    TEST_ASSERT(published != NULL, "published ACL allocated");
    if (!published)
        return;

    acl_t *copy = acl_clone(published);
    TEST_ASSERT(copy != NULL && copy != published, "clone is a new ACL");
    if (!copy) {
        acl_put(published);
        return;
    }
    TEST_ASSERT_EQ(copy->refcnt, 1, "clone has a private reference");
    TEST_ASSERT_EQ(published->refcnt, 1, "original keeps its reference");
    TEST_ASSERT_EQ(copy->n, published->n, "clone has the same entry count");
    TEST_ASSERT_EQ(kstat_read(KSTAT_ACL_LIVE), baseline + 2,
                   "both ACLs are counted");

    acl_set_entry(copy, ACL_MASK, 0, 2);
    TEST_ASSERT_EQ(published->e[4].perm, 4,
                   "editing the clone leaves the published ACL");
    TEST_ASSERT_EQ(copy->e[4].perm, 2, "the clone carries the new mask");

    acl_put(copy);
    acl_put(published);
    TEST_ASSERT_EQ(kstat_read(KSTAT_ACL_LIVE), baseline,
                   "both ACLs released");
}

static void test_object_security(void)
{
    printf("object security:\n");

    const int64_t baseline = kstat_read(KSTAT_ACL_LIVE);
    object_security_t sec;

    object_security_init(&sec, 1000, 2000, 0644);
    TEST_ASSERT_EQ(sec.owner_uid, 1000, "owner uid stored");
    TEST_ASSERT_EQ(sec.owner_gid, 2000, "owner gid stored");
    TEST_ASSERT_EQ(sec.mode, 0644, "mode stored");
    TEST_ASSERT(sec.acl == NULL, "no ACL by default");

    acl_t *acl = make_extended_acl();
    object_security_set_acl(&sec, acl);
    TEST_ASSERT_EQ(acl->refcnt, 2, "publishing takes its own reference");
    TEST_ASSERT_EQ(kstat_read(KSTAT_ACL_LIVE), baseline + 1,
                   "one ACL is live");
    acl_put(acl);
    TEST_ASSERT_EQ(sec.acl->refcnt, 1, "the object keeps the last reference");

    object_security_t copy;
    object_security_copy(&copy, &sec);
    TEST_ASSERT_EQ(copy.acl->refcnt, 2,
                   "copy shares the ACL with a new reference");
    TEST_ASSERT_EQ(copy.owner_uid, 1000, "copy carries the owner");

    object_security_release(&copy);
    TEST_ASSERT_EQ(sec.acl->refcnt, 1,
                   "releasing the copy leaves the original");

    object_security_set_acl(&sec, NULL);
    TEST_ASSERT_EQ(kstat_read(KSTAT_ACL_LIVE), baseline,
                   "clearing the ACL releases it");
    TEST_ASSERT(sec.acl == NULL, "cleared ACL is NULL");
}

int main(void)
{
    printf("object security / ACL host tests\n");
    printf("===============================\n");

    test_refcount();
    test_validation();
    test_editing();
    test_mode_sync();
    test_from_mode();
    test_cow();
    test_object_security();

    printf("\n%d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed == 0 ? 0 : 1;
}
