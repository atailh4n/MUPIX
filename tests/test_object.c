// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side tests for the object manager core.
 *
 * These tests compile the REAL kernel/object/object.c (see
 * scripts/run_tests.sh) and provide the few kernel symbols it needs:
 * counting kmalloc/kfree wrappers and a panic stub.  At the end the
 * allocator counters must balance: no leaked blocks or bytes.
 */

#include <kernel/object.h>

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

#define TEST_ASSERT_EQ(a, b, msg) \
    TEST_ASSERT((a) == (b), msg " (expected " #a " == " #b ")")

/* ------------------------------------------------------------------ */
/* Kernel symbols required by object.c                                 */
/* ------------------------------------------------------------------ */

static size_t alloc_blocks = 0;
static size_t free_blocks = 0;
static size_t alloc_bytes = 0;
static size_t free_bytes = 0;

void *kmalloc(size_t size)
{
    size_t *block = malloc(sizeof(size_t) + size);

    if (!block)
        return NULL;

    *block = size;
    alloc_blocks++;
    alloc_bytes += size;
    return block + 1;
}

void kfree(void *ptr)
{
    size_t *block;

    if (!ptr)
        return;

    block = (size_t *)ptr - 1;
    free_blocks++;
    free_bytes += *block;
    free(block);
}

void panic(const char *msg)
{
    fprintf(stderr, "PANIC: %s\n", msg);
    abort();
}

/* ------------------------------------------------------------------ */
/* Test types                                                          */
/* ------------------------------------------------------------------ */

static int destroy_count = 0;

static void counting_destroy(object_header_t *object)
{
    (void)object;
    destroy_count++;
}

static object_type_t counting_type = {
    .name = "counting",
    .parse = NULL,
    .destroy = counting_destroy,
};

static int parse_calls = 0;
static char parse_seen[128];
static object_header_t *parse_target = NULL;

static int mock_parse(object_header_t *object, const char *remaining_path,
                      uint32_t access, const cred_t *cred,
                      object_header_t **out_object)
{
    (void)object;
    (void)access;
    (void)cred;

    parse_calls++;
    snprintf(parse_seen, sizeof(parse_seen), "%s", remaining_path);

    if (strcmp(remaining_path, "fail") == 0)
        return OBJ_ERR_NOT_FOUND;

    object_reference(parse_target);
    *out_object = parse_target;
    return OBJ_OK;
}

static object_type_t mock_type = {
    .name = "mock",
    .parse = mock_parse,
    .destroy = NULL,
};

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

/* Stand-in credentials: uid N with no groups and no capabilities. */
static cred_t g_cred0;
static cred_t g_cred1;
static cred_t g_cred7;
static cred_t g_cred8;

static void init_test_creds(void)
{
    static const uid_t ids[] = { 0, 1, 7, 8 };
    cred_t *creds[] = { &g_cred0, &g_cred1, &g_cred7, &g_cred8 };

    for (int i = 0; i < 4; i++)
    {
        memset(creds[i], 0, sizeof(*creds[i]));
        creds[i]->refcnt = 1;
        creds[i]->uid = creds[i]->euid = creds[i]->suid = ids[i];
    }
}

static object_header_t *make_named(const char *name, object_type_t *type,
                                   size_t body_size,
                                   const object_security_t *security)
{
    object_header_t *object = object_create(type, body_size, security);

    if (!object)
        return NULL;

    if (object_insert(object, object_root(), name) != OBJ_OK) {
        object_dereference(object);
        return NULL;
    }

    return object;
}

static void cleanup_named(object_header_t *object)
{
    if (!object)
        return;
    object_remove(object);
    object_dereference(object);
}

/* ------------------------------------------------------------------ */
/* Tests                                                               */
/* ------------------------------------------------------------------ */

/* 1. create/insert/open/close: the name is visible, the handle resolves,
 *    and the last close destroys the object and unlinks its name. */
static void test_open_close(void)
{
    object_handle_table_t table;
    object_header_t *object;
    handle_t handle = OBJECT_HANDLE_INVALID;
    uint32_t granted = 0;

    printf("\n=== Test: create/insert/open/close ===\n");
    destroy_count = 0;
    object_handle_table_init(&table);

    object = make_named("t1", &counting_type, 16, NULL);
    TEST_ASSERT(object != NULL, "object created and named");

    TEST_ASSERT_EQ(object_open(object_root(), "/t1", OBJECT_ACCESS_READ, &g_cred1,
                               &table, &handle, &granted),
                   OBJ_OK, "open by name");
    TEST_ASSERT(handle != OBJECT_HANDLE_INVALID, "handle is valid");
    TEST_ASSERT(granted == OBJECT_ACCESS_READ,
                "least privilege grants only requested access");
    TEST_ASSERT(object_from_handle(&table, handle, OBJECT_ACCESS_READ) == object,
                "handle resolves to the object");
    TEST_ASSERT(object_from_handle(&table, handle, OBJECT_ACCESS_WRITE) == NULL,
                "unrequested write bit is not granted");

    /* The handle now owns the only reference. */
    object_dereference(object);
    TEST_ASSERT_EQ(destroy_count, 0, "object alive through the handle");

    TEST_ASSERT_EQ(object_close(&table, handle), OBJ_OK, "close");
    TEST_ASSERT_EQ(destroy_count, 1, "destroyed on last close");

    handle = OBJECT_HANDLE_INVALID;
    TEST_ASSERT_EQ(object_open(object_root(), "/t1", OBJECT_ACCESS_READ, &g_cred1,
                               &table, &handle, NULL),
                   OBJ_ERR_NOT_FOUND, "name entry gone after destroy");
    TEST_ASSERT_EQ(table.count, 0, "table empty");

    object_handle_table_destroy(&table);
}

/* 2. A name is weak: it does not keep the object alive, a handle does. */
static void test_weak_name(void)
{
    object_handle_table_t table;
    object_header_t *object;
    handle_t handle;

    printf("\n=== Test: weak names ===\n");
    destroy_count = 0;
    object_handle_table_init(&table);

    object = make_named("weak", &counting_type, 0, NULL);
    TEST_ASSERT(object != NULL, "named object created");
    TEST_ASSERT_EQ(object->ref_count, 1, "name adds no reference");

    TEST_ASSERT_EQ(object_open(object_root(), "weak", OBJECT_ACCESS_READ, &g_cred1,
                               &table, &handle, NULL),
                   OBJ_OK, "open");
    TEST_ASSERT_EQ(object->ref_count, 2, "handle added one reference");

    object_dereference(object);  /* drop the creator's reference */
    TEST_ASSERT_EQ(object->ref_count, 1, "handle keeps it alive");
    TEST_ASSERT_EQ(destroy_count, 0, "not destroyed while handle is open");

    TEST_ASSERT_EQ(object_close(&table, handle), OBJ_OK, "close");
    TEST_ASSERT_EQ(destroy_count, 1, "destroyed exactly once");

    object_handle_table_destroy(&table);
}

/* 3. Generations: a stale handle never resolves to a reused slot. */
static void test_generation(void)
{
    object_handle_table_t table;
    object_header_t *a;
    object_header_t *b;
    handle_t old_handle;
    handle_t new_handle;

    printf("\n=== Test: handle generations ===\n");
    object_handle_table_init(&table);

    a = make_named("gen_a", &counting_type, 0, NULL);
    b = make_named("gen_b", &counting_type, 0, NULL);
    TEST_ASSERT(a != NULL && b != NULL, "two named objects");

    TEST_ASSERT_EQ(object_open(object_root(), "gen_a", OBJECT_ACCESS_READ, &g_cred1,
                               &table, &old_handle, NULL),
                   OBJ_OK, "open first object");
    TEST_ASSERT_EQ(object_close(&table, old_handle), OBJ_OK, "close first");

    TEST_ASSERT_EQ(object_open(object_root(), "gen_b", OBJECT_ACCESS_READ, &g_cred1,
                               &table, &new_handle, NULL),
                   OBJ_OK, "open second object (reuses the slot)");

    TEST_ASSERT_EQ(OBJECT_HANDLE_INDEX(old_handle),
                   OBJECT_HANDLE_INDEX(new_handle),
                   "same slot index");
    TEST_ASSERT(OBJECT_HANDLE_GENERATION(old_handle) !=
                OBJECT_HANDLE_GENERATION(new_handle),
                "generation changed");
    TEST_ASSERT(object_from_handle(&table, old_handle, 0) == NULL,
                "stale handle fails");
    TEST_ASSERT(object_from_handle(&table, new_handle, 0) == b,
                "new handle works");

    TEST_ASSERT_EQ(object_close(&table, new_handle), OBJ_OK, "close second");
    cleanup_named(a);
    cleanup_named(b);
    object_handle_table_destroy(&table);
}

/* 4. Access is decided once at open; from_handle only checks the mask. */
static void test_access(void)
{
    object_security_t security;
    object_handle_table_t table;
    object_header_t *object;
    handle_t handle;
    uint32_t granted = 0;

    printf("\n=== Test: access check ===\n");
    object_handle_table_init(&table);
    object_security_init(&security, 7, 100, 0704);

    object = make_named("acc", &counting_type, 0, &security);
    TEST_ASSERT(object != NULL, "restricted object created");

    TEST_ASSERT_EQ(object_open(object_root(), "acc", OBJECT_ACCESS_ALL, &g_cred7,
                               &table, &handle, &granted),
                   OBJ_OK, "owner opens with all access");
    TEST_ASSERT_EQ(granted, OBJECT_ACCESS_ALL, "owner granted ALL");
    TEST_ASSERT(object_from_handle(&table, handle, OBJECT_ACCESS_WRITE) == object,
                "owner handle allows write");
    TEST_ASSERT_EQ(object_close(&table, handle), OBJ_OK, "close owner handle");

    TEST_ASSERT_EQ(object_open(object_root(), "acc", OBJECT_ACCESS_READ, &g_cred8,
                               &table, &handle, &granted),
                   OBJ_OK, "non-owner opens with mode access");
    TEST_ASSERT_EQ(granted, OBJECT_ACCESS_READ, "non-owner granted mode only");
    TEST_ASSERT(object_from_handle(&table, handle, OBJECT_ACCESS_READ) == object,
                "inside granted mask succeeds");
    TEST_ASSERT(object_from_handle(&table, handle, OBJECT_ACCESS_WRITE) == NULL,
                "outside granted mask fails");
    TEST_ASSERT_EQ(object_close(&table, handle), OBJ_OK, "close non-owner handle");

    TEST_ASSERT_EQ(object_open(object_root(), "acc", OBJECT_ACCESS_WRITE, &g_cred8,
                               &table, &handle, NULL),
                   OBJ_ERR_ACCESS, "open with un-granted bit fails");

    TEST_ASSERT_EQ(object_open(object_root(), "acc", 0, &g_cred8,
                               &table, &handle, NULL),
                   OBJ_ERR_ACCESS, "open with zero access fails");

    /* Owner requesting READ only gets READ (no privilege inflation). */
    TEST_ASSERT_EQ(object_open(object_root(), "acc", OBJECT_ACCESS_READ, &g_cred7,
                               &table, &handle, &granted),
                   OBJ_OK, "owner opens read-only");
    TEST_ASSERT_EQ(granted, OBJECT_ACCESS_READ,
                   "owner read-only grant is not inflated");
    TEST_ASSERT(object_from_handle(&table, handle, OBJECT_ACCESS_WRITE) == NULL,
                "owner read-only handle denies write");
    TEST_ASSERT_EQ(object_close(&table, handle), OBJ_OK,
                   "close owner read-only handle");

    /* mode == 0 object: non-owner cannot bypass even with access == 0. */
    {
        object_security_t locked;
        object_header_t *priv;

        object_security_init(&locked, 0, 0, 0);
        priv = make_named("priv", &counting_type, 0, &locked);
        TEST_ASSERT(priv != NULL, "mode-0 object created");
        TEST_ASSERT_EQ(object_open(object_root(), "priv", 0, &g_cred8,
                                   &table, &handle, NULL),
                       OBJ_ERR_ACCESS,
                       "non-owner cannot open mode-0 object with access == 0");
        TEST_ASSERT_EQ(object_open(object_root(), "priv", OBJECT_ACCESS_READ, &g_cred8,
                                   &table, &handle, NULL),
                       OBJ_ERR_ACCESS,
                       "non-owner cannot open mode-0 object with READ");
        cleanup_named(priv);
    }

    cleanup_named(object);
    object_handle_table_destroy(&table);
}

/* 5. Parse: called with the exact remaining path; result is referenced;
 *    a failing parse propagates. */
static void test_parse(void)
{
    object_handle_table_t table;
    object_header_t *mock;
    handle_t handle;

    printf("\n=== Test: parse method ===\n");
    object_handle_table_init(&table);

    parse_calls = 0;
    parse_seen[0] = '\0';
    parse_target = object_create(&counting_type, 0, NULL);
    mock = make_named("mock", &mock_type, 0, NULL);
    TEST_ASSERT(parse_target != NULL && mock != NULL, "mock namespace created");

    TEST_ASSERT_EQ(object_open(object_root(), "/mock/foo/bar",
                               OBJECT_ACCESS_READ, &g_cred1, &table, &handle, NULL),
                   OBJ_OK, "open through parse");
    TEST_ASSERT_EQ(parse_calls, 1, "parse called once");
    TEST_ASSERT(strcmp(parse_seen, "foo/bar") == 0,
                "parse received the exact remaining path");
    TEST_ASSERT(object_from_handle(&table, handle, 0) == parse_target,
                "handle is the parsed object");
    TEST_ASSERT_EQ(parse_target->ref_count, 2,
                   "parse result was referenced (creator + handle)");
    TEST_ASSERT_EQ(object_close(&table, handle), OBJ_OK, "close parsed handle");

    parse_calls = 0;
    TEST_ASSERT_EQ(object_open(object_root(), "/mock/fail", OBJECT_ACCESS_READ, &g_cred1,
                               &table, &handle, NULL),
                   OBJ_ERR_NOT_FOUND, "failing parse propagates");
    TEST_ASSERT_EQ(parse_calls, 1, "failing parse was called");
    TEST_ASSERT(strcmp(parse_seen, "fail") == 0, "failing remaining path exact");

    cleanup_named(mock);
    object_dereference(parse_target);
    parse_target = NULL;
    object_handle_table_destroy(&table);
}

/* 6. Duplicate names are rejected; remove makes the object temporary. */
static void test_duplicate_and_remove(void)
{
    object_handle_table_t table;
    object_header_t *a;
    object_header_t *b;
    handle_t handle;

    printf("\n=== Test: duplicate insert / remove ===\n");
    object_handle_table_init(&table);

    a = make_named("dup", &counting_type, 0, NULL);
    b = object_create(&counting_type, 0, NULL);
    TEST_ASSERT(a != NULL && b != NULL, "objects created");

    TEST_ASSERT_EQ(object_insert(b, object_root(), "dup"), OBJ_ERR_EXISTS,
                   "duplicate name rejected");
    TEST_ASSERT_EQ(object_insert(a, object_root(), "dup2"), OBJ_ERR_EXISTS,
                   "one name per object in 2.1");

    TEST_ASSERT_EQ(object_open(object_root(), "dup", OBJECT_ACCESS_READ, &g_cred1,
                               &table, &handle, NULL),
                   OBJ_OK, "open before remove");
    TEST_ASSERT_EQ(object_remove(a), OBJ_OK, "remove name");
    TEST_ASSERT_EQ(object_open(object_root(), "dup", OBJECT_ACCESS_READ, &g_cred1,
                               &table, &handle, NULL),
                   OBJ_ERR_NOT_FOUND, "open by name fails after remove");
    TEST_ASSERT(object_from_handle(&table, handle, 0) == a,
                "existing handle still works");
    TEST_ASSERT_EQ(object_close(&table, handle), OBJ_OK, "close");

    object_dereference(a);
    object_dereference(b);
    object_handle_table_destroy(&table);
}

/* 7. Two handles to one object: destroyed only after the second close. */
static void test_two_handles(void)
{
    object_handle_table_t table;
    object_header_t *object;
    handle_t h1;
    handle_t h2;

    printf("\n=== Test: two handles, one object ===\n");
    destroy_count = 0;
    object_handle_table_init(&table);

    object = make_named("two", &counting_type, 0, NULL);
    TEST_ASSERT(object != NULL, "object created");

    TEST_ASSERT_EQ(object_open(object_root(), "two", OBJECT_ACCESS_READ, &g_cred1,
                               &table, &h1, NULL), OBJ_OK, "first open");
    TEST_ASSERT_EQ(object_open(object_root(), "two", OBJECT_ACCESS_READ, &g_cred1,
                               &table, &h2, NULL), OBJ_OK, "second open");
    object_dereference(object);  /* only the handles keep it alive */

    TEST_ASSERT_EQ(object_close(&table, h1), OBJ_OK, "close first handle");
    TEST_ASSERT_EQ(destroy_count, 0, "still alive with one handle");
    TEST_ASSERT_EQ(object_close(&table, h2), OBJ_OK, "close second handle");
    TEST_ASSERT_EQ(destroy_count, 1, "destroyed once after the last close");

    object_handle_table_destroy(&table);
}

/* 8. Table destroy releases every handle and every object exactly once. */
static void test_table_destroy(void)
{
    object_handle_table_t table;
    object_header_t *a;
    object_header_t *b;
    handle_t handle;

    printf("\n=== Test: handle table destroy ===\n");
    destroy_count = 0;
    object_handle_table_init(&table);

    a = make_named("td_a", &counting_type, 0, NULL);
    b = make_named("td_b", &counting_type, 0, NULL);
    TEST_ASSERT(a != NULL && b != NULL, "two objects created");

    TEST_ASSERT_EQ(object_open(object_root(), "td_a", OBJECT_ACCESS_READ, &g_cred1,
                               &table, &handle, NULL), OBJ_OK, "open a");
    TEST_ASSERT_EQ(object_open(object_root(), "td_b", OBJECT_ACCESS_READ, &g_cred1,
                               &table, &handle, NULL), OBJ_OK, "open b");
    TEST_ASSERT_EQ(table.count, 2, "two handles installed");

    object_dereference(a);
    object_dereference(b);

    object_handle_table_destroy(&table);
    TEST_ASSERT_EQ(destroy_count, 2, "both objects destroyed exactly once");
    TEST_ASSERT_EQ(table.count, 0, "table count zeroed");
    TEST_ASSERT(table.slots[0].object == NULL && table.slots[1].object == NULL,
                "slots zeroed");
}

/* 9. Path edge cases and the depth limit. */
static void test_paths(void)
{
    object_handle_table_t table;
    object_header_t *object;
    handle_t handle;
    char deep[256];
    size_t pos = 0;

    printf("\n=== Test: path edge cases ===\n");
    object_handle_table_init(&table);

    object = make_named("edge", &counting_type, 0, NULL);
    TEST_ASSERT(object != NULL, "object created");

    TEST_ASSERT_EQ(object_open(object_root(), "", OBJECT_ACCESS_READ, &g_cred1,
                               &table, &handle, NULL), OBJ_OK, "open \"\"");
    TEST_ASSERT(object_from_handle(&table, handle, 0) == object_root(),
                "\"\" opens the root");
    object_close(&table, handle);

    TEST_ASSERT_EQ(object_open(object_root(), "/", OBJECT_ACCESS_READ, &g_cred1,
                               &table, &handle, NULL), OBJ_OK, "open \"/\"");
    TEST_ASSERT(object_from_handle(&table, handle, 0) == object_root(),
                "\"/\" opens the root");
    object_close(&table, handle);

    TEST_ASSERT_EQ(object_open(object_root(), "//edge", OBJECT_ACCESS_READ, &g_cred1,
                               &table, &handle, NULL),
                   OBJ_OK, "open \"//edge\"");
    TEST_ASSERT(object_from_handle(&table, handle, 0) == object,
                "\"//edge\" resolves the object");
    object_close(&table, handle);

    TEST_ASSERT_EQ(object_open(object_root(), "edge/", OBJECT_ACCESS_READ, &g_cred1,
                               &table, &handle, NULL),
                   OBJ_OK, "open \"edge/\"");
    TEST_ASSERT(object_from_handle(&table, handle, 0) == object,
                "\"edge/\" resolves the object");
    object_close(&table, handle);

    TEST_ASSERT_EQ(object_open(object_root(), "/edge", OBJECT_ACCESS_READ, &g_cred1,
                               &table, &handle, NULL),
                   OBJ_OK, "open \"/edge\" (leading slash skipped)");
    object_close(&table, handle);

    TEST_ASSERT_EQ(object_open(object_root(), "edge/extra", OBJECT_ACCESS_READ, &g_cred1,
                               &table, &handle, NULL),
                   OBJ_ERR_NOT_FOUND, "non-directory cannot continue a path");

    for (int i = 0; i < 33; i++) {
        memcpy(deep + pos, "a/", 2);
        pos += 2;
    }
    deep[pos] = '\0';
    TEST_ASSERT_EQ(object_open(object_root(), deep, OBJECT_ACCESS_READ, &g_cred1,
                               &table, &handle, NULL),
                   OBJ_ERR_TOO_DEEP, "33 components exceed the depth limit");

    cleanup_named(object);
    object_handle_table_destroy(&table);
}

/* 10. Duplicate: two independent slots share one object. */
static void test_duplicate(void)
{
    object_handle_table_t src;
    object_handle_table_t dst;
    object_header_t *object;
    handle_t h1 = OBJECT_HANDLE_INVALID;
    handle_t h2 = OBJECT_HANDLE_INVALID;
    handle_t bad = OBJECT_HANDLE_INVALID;

    printf("\n=== Test: handle duplicate ===\n");
    destroy_count = 0;
    object_handle_table_init(&src);
    object_handle_table_init(&dst);

    object = make_named("dup_handle", &counting_type, 0, NULL);
    TEST_ASSERT(object != NULL, "object created");
    TEST_ASSERT_EQ(object_open(object_root(), "dup_handle", OBJECT_ACCESS_READ, &g_cred1,
                               &src, &h1, NULL), OBJ_OK, "open source handle");
    object_dereference(object); /* only the handles keep it alive */

    TEST_ASSERT_EQ(object_handle_duplicate(&src, h1, &dst, &h2), OBJ_OK,
                   "duplicate into second table");
    TEST_ASSERT_EQ(dst.count, 1, "duplicate occupies a destination slot");
    TEST_ASSERT_EQ(object->ref_count, 2, "duplicate added one reference");
    TEST_ASSERT(object_from_handle(&dst, h2, OBJECT_ACCESS_READ) == object,
                "duplicate resolves in the destination");

    TEST_ASSERT_EQ(object_close(&src, h1), OBJ_OK, "close source handle");
    TEST_ASSERT_EQ(destroy_count, 0, "object alive through the duplicate");
    TEST_ASSERT(object_from_handle(&dst, h2, OBJECT_ACCESS_READ) == object,
                "duplicate still valid after source close");

    TEST_ASSERT_EQ(object_handle_duplicate(&src, h1, &dst, &bad),
                   OBJ_ERR_HANDLE, "duplicate of a stale handle fails");
    TEST_ASSERT_EQ(object_handle_duplicate(&src, OBJECT_HANDLE_INVALID, &dst, &bad),
                   OBJ_ERR_HANDLE, "duplicate of the invalid handle fails");

    TEST_ASSERT_EQ(object_close(&dst, h2), OBJ_OK, "close duplicate");
    TEST_ASSERT_EQ(destroy_count, 1, "destroyed after the last close");

    object_handle_table_destroy(&src);
    object_handle_table_destroy(&dst);
}

/* 11. Duplicating into a full table fails and leaves the source untouched. */
static void test_duplicate_full(void)
{
    object_handle_table_t src;
    object_handle_table_t full;
    object_header_t *object;
    handle_t h = OBJECT_HANDLE_INVALID;
    handle_t out = OBJECT_HANDLE_INVALID;
    uint32_t refs;
    int filled = 1;

    printf("\n=== Test: duplicate into a full table ===\n");
    destroy_count = 0;
    object_handle_table_init(&src);
    object_handle_table_init(&full);

    object = make_named("dup_full", &counting_type, 0, NULL);
    TEST_ASSERT(object != NULL, "object created");
    TEST_ASSERT_EQ(object_open(object_root(), "dup_full", OBJECT_ACCESS_READ, &g_cred1,
                               &src, &h, NULL), OBJ_OK, "open source handle");

    for (uint32_t i = 1; i < OBJECT_HANDLE_TABLE_CAPACITY; i++) {
        handle_t tmp;
        if (object_handle_duplicate(&src, h, &full, &tmp) != OBJ_OK) {
            filled = 0;
            break;
        }
    }
    TEST_ASSERT(filled, "destination filled to capacity");
    TEST_ASSERT_EQ(full.count, OBJECT_HANDLE_TABLE_CAPACITY - 1,
                   "destination is full");

    refs = object->ref_count;
    TEST_ASSERT_EQ(object_handle_duplicate(&src, h, &full, &out),
                   OBJ_ERR_NO_MEMORY, "duplicate into a full table fails");
    TEST_ASSERT_EQ(object->ref_count, refs,
                   "failed duplicate left the refcount unchanged");
    TEST_ASSERT(object_from_handle(&src, h, OBJECT_ACCESS_READ) == object,
                "source handle still valid after the failure");
    TEST_ASSERT_EQ(full.count, OBJECT_HANDLE_TABLE_CAPACITY - 1,
                   "destination unchanged by the failure");

    object_handle_table_destroy(&full);
    object_dereference(object);
    object_handle_table_destroy(&src);
}


/* 12b. Attenuation: restrict only ever removes rights from a handle. */
static void test_restrict(void)
{
    object_handle_table_t table;
    object_header_t *object;
    handle_t h = OBJECT_HANDLE_INVALID;
    handle_t ro = OBJECT_HANDLE_INVALID;
    handle_t wide = OBJECT_HANDLE_INVALID;

    printf("\n=== Test: handle attenuation ===\n");
    object_handle_table_init(&table);

    object = make_named("atten", &counting_type, 0, NULL);
    TEST_ASSERT(object != NULL, "object created");
    TEST_ASSERT_EQ(object_open(object_root(), "atten",
                               OBJECT_ACCESS_READ | OBJECT_ACCESS_WRITE,
                               &g_cred1, &table, &h, NULL),
                   OBJ_OK, "open with READ|WRITE");

    TEST_ASSERT_EQ(object_handle_restrict(&table, h, OBJECT_ACCESS_READ, &ro),
                   OBJ_OK, "restrict to READ");
    TEST_ASSERT(object_from_handle(&table, ro, OBJECT_ACCESS_READ) == object,
                "restricted handle keeps READ");
    TEST_ASSERT(object_from_handle(&table, ro, OBJECT_ACCESS_WRITE) == NULL,
                "restricted handle lost WRITE");
    TEST_ASSERT(object_from_handle(&table, h, OBJECT_ACCESS_WRITE) == object,
                "the original handle is unchanged");

    /* A mask naming rights the handle never had cannot add them back. */
    TEST_ASSERT_EQ(object_handle_restrict(&table, ro, OBJECT_ACCESS_ALL, &wide),
                   OBJ_OK, "restrict with a wider mask succeeds");
    TEST_ASSERT(object_from_handle(&table, wide, OBJECT_ACCESS_READ) == object,
                "the derived handle keeps READ");
    TEST_ASSERT(object_from_handle(&table, wide, OBJECT_ACCESS_WRITE) == NULL,
                "a wider mask does not widen the grant");

    TEST_ASSERT_EQ(object_close(&table, wide), OBJ_OK, "close wide");
    TEST_ASSERT_EQ(object_close(&table, ro), OBJ_OK, "close restricted");
    TEST_ASSERT_EQ(object_close(&table, h), OBJ_OK, "close original");
    object_dereference(object); /* drop the creator's reference */
    object_handle_table_destroy(&table);
}

/* 12. Capability transfer primitives: lookup exposes the grant, and
 *     insert_granted installs it without an owner/mode check. */static void test_handle_granted(void)
{
    object_handle_table_t src;
    object_handle_table_t dst;
    object_header_t *object;
    object_header_t *found = NULL;
    uint32_t granted = 0;
    uint32_t copied = 0;
    handle_t h = OBJECT_HANDLE_INVALID;
    handle_t h2 = OBJECT_HANDLE_INVALID;

    printf("\n=== Test: handle lookup / insert_granted ===\n");
    destroy_count = 0;
    object_handle_table_init(&src);
    object_handle_table_init(&dst);

    object = make_named("granted", &counting_type, 0, NULL);
    TEST_ASSERT(object != NULL, "object created");
    TEST_ASSERT_EQ(object_open(object_root(), "granted", OBJECT_ACCESS_READ, &g_cred1,
                               &src, &h, &granted), OBJ_OK, "open source handle");

    TEST_ASSERT_EQ(object_handle_lookup(&src, h, &found, &copied), OBJ_OK,
                   "lookup succeeds");
    TEST_ASSERT(found == object, "lookup returned the object");
    TEST_ASSERT_EQ(copied, granted, "lookup returned the granted access");
    TEST_ASSERT_EQ(object_handle_lookup(&src, OBJECT_HANDLE_INVALID, &found,
                                        &copied),
                   OBJ_ERR_HANDLE, "lookup of the invalid handle fails");

    object_reference(object);
    TEST_ASSERT_EQ(object_handle_insert_granted(&dst, object, granted, &h2),
                   OBJ_OK, "insert_granted succeeds");
    object_dereference(object); /* the two handles keep it alive now */
    TEST_ASSERT(object_from_handle(&dst, h2, granted) == object,
                "transferred handle resolves");
    TEST_ASSERT_EQ(dst.slots[OBJECT_HANDLE_INDEX(h2)].granted_access, granted,
                   "transferred handle kept the same grant");

    TEST_ASSERT_EQ(object_close(&dst, h2), OBJ_OK, "close transferred handle");
    TEST_ASSERT_EQ(object_close(&src, h), OBJ_OK, "close source handle");
    TEST_ASSERT_EQ(destroy_count, 1, "destroyed after the last close");

    object_handle_table_destroy(&src);
    object_handle_table_destroy(&dst);
}

/* ------------------------------------------------------------------ */
/* Main                                                                */
/* ------------------------------------------------------------------ */

int main(void)
{
    object_header_t *leftover;

    printf("Object Manager Tests\n");
    printf("====================\n");

    init_test_creds();
    TEST_ASSERT_EQ(object_init(), OBJ_OK, "object_init");
    TEST_ASSERT(object_root() != NULL, "root object exists");
    TEST_ASSERT_EQ(object_root()->ref_count, 1, "root has one global reference");

    test_open_close();
    test_weak_name();
    test_generation();
    test_access();
    test_parse();
    test_duplicate_and_remove();
    test_two_handles();
    test_table_destroy();
    test_paths();
    test_duplicate();
    test_duplicate_full();
    test_restrict();
    test_handle_granted();

    /*
     * 10. Directory destroy frees its name entries: leave one named object
     * in the root, destroy the root, and confirm the entry was detached.
     * The leak counters below prove the entries were actually freed.
     */
    printf("\n=== Test: directory destroy ===\n");
    leftover = object_create(&counting_type, 0, NULL);
    TEST_ASSERT(leftover != NULL, "leftover object created");
    TEST_ASSERT_EQ(object_insert(leftover, object_root(), "leftover"), OBJ_OK,
                   "leftover named in root");
    TEST_ASSERT(leftover->name_entry != NULL, "name entry linked");

    object_dereference(object_root());  /* destroys root and its entries */
    TEST_ASSERT(leftover->name_entry == NULL,
                "root destroy detached the name entry");
    object_dereference(leftover);

    printf("\n=== Allocator accounting ===\n");
    printf("  blocks: %zu allocated, %zu freed\n", alloc_blocks, free_blocks);
    printf("  bytes:  %zu allocated, %zu freed\n", alloc_bytes, free_bytes);
    TEST_ASSERT_EQ(alloc_blocks, free_blocks, "no leaked blocks");
    TEST_ASSERT_EQ(alloc_bytes, free_bytes, "no leaked bytes");

    printf("\n====================\n");
    printf("Results: %d passed, %d failed\n", tests_passed, tests_failed);

    return tests_failed > 0 ? 1 : 0;
}
