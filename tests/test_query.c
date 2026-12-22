// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * tests/test_query.c - host ABI and policy test for SYS_QUERY (task 02 V6).
 *
 * Compiles the exact policy helpers the kernel runs (kernel/include/
 * kernel/query.h) and locks the wire records published in
 * libc/include/query.h: sizes, offsets, alignment, VFS_PATH_MAX, the
 * authority matrix and the SYS_QUERY_ALL visibility filter that decides
 * what is counted.
 */
#include <kernel/query.h>

#include <cred.h>
#include <query.h>
#include <mount.h>

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int tests_passed = 0;
static int tests_failed = 0;

#define TEST_ASSERT(cond, msg) \
    do { \
        if (cond) { \
            printf("  PASS: %s\n", msg); \
            tests_passed++; \
        } else { \
            printf("  FAIL: %s (line %d)\n", msg, __LINE__); \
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
            printf("  FAIL: %s (got %lld, expected %lld, line %d)\n", \
                   msg, a_, e_, __LINE__); \
            tests_failed++; \
        } \
    } while (0)

/* ------------------------------------------------------------------ */
/* Layout contract                                                     */
/* ------------------------------------------------------------------ */

#define CHECK_LAYOUT(type, size) \
    do { \
        TEST_ASSERT_EQ(sizeof(type), (size), #type " size is ABI"); \
        TEST_ASSERT(sizeof(type) % 8 == 0, #type " is a multiple of 8 bytes"); \
    } while (0)

static void test_layout(void)
{
    printf("\n=== Test: record layout and alignment ===\n");

    TEST_ASSERT_EQ(VFS_PATH_MAX, 256,
                   "VFS_PATH_MAX is the 256-byte ABI constant");
    TEST_ASSERT_EQ(QUERY_MAX_LEN, 64u * 1024u,
                   "query buffers are capped at 64 KiB");

    CHECK_LAYOUT(query_list_hdr_t, 16);
    CHECK_LAYOUT(query_proc_basic_t, 40);
    CHECK_LAYOUT(query_proc_cred_t, 184);
    CHECK_LAYOUT(query_proc_vm_t, 40);
    CHECK_LAYOUT(query_proc_handle_t, 32);
    CHECK_LAYOUT(query_thread_basic_t, 40);
    CHECK_LAYOUT(query_endpoint_info_t, 32);
    CHECK_LAYOUT(query_mount_info_t, 344);
    CHECK_LAYOUT(query_sys_mem_t, 40);
    CHECK_LAYOUT(query_sys_uptime_t, 16);

    /* MOUNT_LIST's target field is the full ABI path width. */
    TEST_ASSERT_EQ(sizeof(((query_mount_info_t *)0)->target), VFS_PATH_MAX,
                   "MOUNT_LIST.target is VFS_PATH_MAX bytes");

    /* Header field order and offsets. */
    TEST_ASSERT_EQ(offsetof(query_list_hdr_t, total), 0, "hdr.total at 0");
    TEST_ASSERT_EQ(offsetof(query_list_hdr_t, index), 4, "hdr.index at 4");
    TEST_ASSERT_EQ(offsetof(query_list_hdr_t, count), 8, "hdr.count at 8");
    TEST_ASSERT_EQ(offsetof(query_list_hdr_t, reserved), 12,
                   "hdr.reserved at 12");

    /* Every 64-bit field sits on an 8-byte boundary on every architecture. */
    TEST_ASSERT_EQ(offsetof(query_proc_cred_t, cap_permitted) % 8, 0,
                   "PROC_CRED caps are 8-aligned");
    TEST_ASSERT_EQ(offsetof(query_proc_cred_t, groups) % 4, 0,
                   "PROC_CRED groups are 4-aligned");
    TEST_ASSERT_EQ(offsetof(query_proc_vm_t, vm_bytes), 0,
                   "PROC_VM.vm_bytes first");
    TEST_ASSERT_EQ(offsetof(query_proc_vm_t, rss_bytes), 8,
                   "PROC_VM.rss_bytes second");
    TEST_ASSERT_EQ(offsetof(query_sys_mem_t, page_size), 32,
                   "SYS_MEM.page_size last");
    TEST_ASSERT_EQ(offsetof(query_sys_uptime_t, boot_realtime_ns), 8,
                   "SYS_UPTIME.boot_realtime_ns second");

    /* No padding hole is left for an architecture to fill differently. */
    TEST_ASSERT_EQ(sizeof(query_proc_basic_t),
                   4 * sizeof(int32_t) + 2 * sizeof(uint32_t) +
                       QUERY_COMM_MAX,
                   "PROC_BASIC is exactly its fields");
    TEST_ASSERT_EQ(sizeof(query_proc_handle_t),
                   3 * sizeof(uint32_t) + QUERY_TYPE_MAX + sizeof(uint32_t),
                   "PROC_HANDLES is exactly its fields");
}

/* ------------------------------------------------------------------------- */
/* Name serialization                                                         */
/* ------------------------------------------------------------------------- */

static void test_name_serialization(void)
{
    char field[QUERY_COMM_MAX];

    printf("\n=== Test: fixed-width name serialization ===\n");

    memset(field, 0xAA, sizeof(field));
    query_name_copy(field, sizeof(field), "short");
    TEST_ASSERT(strcmp(field, "short") == 0, "short name is copied");
    TEST_ASSERT(field[5] == '\0', "short name is NUL terminated");
    TEST_ASSERT(field[6] == '\0' && field[sizeof(field) - 1] == '\0',
                "padding after a short name is zeroed");

    memset(field, 0xAA, sizeof(field));
    query_name_copy(field, sizeof(field), "0123456789abcdefgh");
    TEST_ASSERT(field[sizeof(field) - 1] == '\0',
                "a long name is truncated with a NUL");
    TEST_ASSERT(memcmp(field, "0123456789abcde", sizeof(field) - 1) == 0,
                "a long name keeps its first N-1 bytes");

    memset(field, 0xAA, sizeof(field));
    query_name_copy(field, sizeof(field), NULL);
    TEST_ASSERT(field[0] == '\0' && field[sizeof(field) - 1] == '\0',
                "a NULL source yields an empty zeroed field");
}

/* ------------------------------------------------------------------------- */
/* Authority matrix                                                           */
/* ------------------------------------------------------------------------- */

static cred_t make_cred(uint32_t euid, cap_t caps)
{
    cred_t c;

    memset(&c, 0, sizeof(c));
    c.refcnt = 1;
    c.uid = euid;
    c.euid = euid;
    c.suid = euid;
    c.cap_effective = caps;
    c.cap_permitted = caps;
    return c;
}

static void test_authority_matrix(void)
{
    printf("\n=== Test: authority matrix ===\n");

    const cred_t user = make_cred(100, 0);
    const cred_t same = make_cred(100, 0);
    const cred_t other = make_cred(200, 0);
    const cred_t admin = make_cred(0, CAP_DAC_READ_SEARCH);
    const cred_t override_only = make_cred(0, CAP_DAC_OVERRIDE);

    TEST_ASSERT(query_cred_can_read(&user, &same, 0),
                "same euid is allowed");
    TEST_ASSERT(query_cred_can_read(&user, &user, 1),
                "own process is allowed even with a changed cred");
    TEST_ASSERT(!query_cred_can_read(&user, &other, 0),
                "different euid without a capability is denied");
    TEST_ASSERT(query_cred_can_read(&admin, &other, 0),
                "CAP_DAC_READ_SEARCH allows a foreign process");
    TEST_ASSERT(!query_cred_can_read(&override_only, &other, 0),
                "CAP_DAC_OVERRIDE grants nothing here");
    TEST_ASSERT(!query_cred_can_read(NULL, &other, 0),
                "no caller credential is denied");
    TEST_ASSERT(query_cred_can_read(NULL, NULL, 1),
                "own process is allowed without a credential snapshot");

    TEST_ASSERT(query_cred_can_list_endpoints(&admin),
                "ENDPOINT_LIST with CAP_DAC_READ_SEARCH");
    TEST_ASSERT(!query_cred_can_list_endpoints(&user),
                "ENDPOINT_LIST without the capability is denied");
    TEST_ASSERT(!query_cred_can_list_endpoints(NULL),
                "ENDPOINT_LIST without a caller credential is denied");
}

/* ------------------------------------------------------------------------- */
/* SYS_QUERY_ALL: total counts only visible rows                              */
/* ------------------------------------------------------------------------- */

typedef struct fake_proc {
    int32_t pid;
    uint32_t euid;
} fake_proc_t;

/*
 * The kernel decides visibility before counting; this is the same rule.
 * Returns the number of visible rows and the number of rows a caller
 * asking from @index would receive with @capacity slots.
 */
static uint32_t visible_total(const fake_proc_t *tab, size_t n,
                              const cred_t *caller, uint32_t caller_pid,
                              uint32_t index, uint32_t capacity,
                              uint32_t *delivered)
{
    uint32_t total = 0;

    *delivered = 0;
    for (size_t i = 0; i < n; i++) {
        cred_t target = make_cred(tab[i].euid, 0);

        if (!query_cred_can_read(caller, &target,
                                 tab[i].pid == (int32_t)caller_pid))
            continue;
        if (total >= index && *delivered < capacity)
            (*delivered)++;
        total++;
    }
    return total;
}

static void test_all_filter(void)
{
    /* PIDs 1..5 with a mix of owners. */
    const fake_proc_t tab[] = {
        { 1, 0 }, { 2, 100 }, { 3, 100 }, { 4, 200 }, { 5, 100 },
    };
    const size_t n = sizeof(tab) / sizeof(tab[0]);
    const cred_t user = make_cred(100, 0);
    const cred_t admin = make_cred(0, CAP_DAC_READ_SEARCH);
    uint32_t delivered;

    printf("\n=== Test: SYS_QUERY_ALL filters before counting ===\n");

    TEST_ASSERT_EQ(visible_total(tab, n, &user, 2, 0, 16, &delivered), 3,
                   "user 100 sees three processes");
    TEST_ASSERT_EQ(delivered, 3, "all three fit");

    TEST_ASSERT_EQ(visible_total(tab, n, &admin, 0, 0, 16, &delivered), 5,
                   "CAP_DAC_READ_SEARCH sees all five");
    TEST_ASSERT_EQ(delivered, 5, "all five fit");

    /* Index counts VISIBLE rows only: index 2 of the user's view is pid 5. */
    TEST_ASSERT_EQ(visible_total(tab, n, &user, 2, 2, 16, &delivered), 3,
                   "index does not change the total");
    TEST_ASSERT_EQ(delivered, 1, "one row left after index 2");

    /* A one-slot buffer pages through the visible rows. */
    TEST_ASSERT_EQ(visible_total(tab, n, &user, 2, 0, 1, &delivered), 3,
                   "total still three with a one-slot buffer");
    TEST_ASSERT_EQ(delivered, 1, "one row delivered per page");
    TEST_ASSERT_EQ(visible_total(tab, n, &user, 2, 3, 1, &delivered), 3,
                   "index == total delivers nothing");
    TEST_ASSERT_EQ(delivered, 0, "no row past the end");
}

int main(void)
{
    printf("=== SYS_QUERY host ABI and policy tests ===\n");
    test_layout();
    test_name_serialization();
    test_authority_matrix();
    test_all_filter();

    printf("\nResults: %d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed == 0 ? 0 : 1;
}
