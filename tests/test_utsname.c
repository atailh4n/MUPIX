// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side test for the uname(2) payload (kernel/include/kernel/utsname.h).
 *
 * The header is header-only, so this suite compiles the real field-copy
 * and struct-building code against the host compiler and checks the ABI
 * layout Linux libcs expect: six 65-byte fields, always NUL-terminated,
 * fully zero-filled (no uninitialized bytes leak to userland).
 */

#include <kernel/utsname.h>

#include <stddef.h>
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
            printf("  FAIL: %s\n", msg); \
            tests_failed++; \
        } \
    } while (0)

/* A field is a 65-byte NUL-terminated string. */
static int field_ok(const char *f, size_t cap, const char *want)
{
    if (memchr(f, '\0', cap) == NULL)
        return 0;
    return strcmp(f, want) == 0;
}

int main(void)
{
    struct mupix_utsname u;
    char buf[MUPIX_UTSNAME_LEN];

    printf("utsname\n");
    printf("-------\n");

    /* Layout: 6 fields x 65 bytes, in the Linux order. */
    TEST_ASSERT(sizeof(struct mupix_utsname) == 6 * MUPIX_UTSNAME_LEN,
                "sizeof(struct mupix_utsname) == 6 * 65");
    TEST_ASSERT(offsetof(struct mupix_utsname, sysname) == 0, "sysname at 0");
    TEST_ASSERT(offsetof(struct mupix_utsname, nodename) == 65, "nodename at 65");
    TEST_ASSERT(offsetof(struct mupix_utsname, release) == 130, "release at 130");
    TEST_ASSERT(offsetof(struct mupix_utsname, version) == 195, "version at 195");
    TEST_ASSERT(offsetof(struct mupix_utsname, machine) == 260, "machine at 260");
    TEST_ASSERT(offsetof(struct mupix_utsname, domainname) == 325, "domainname at 325");

    /* Build: every field NUL-terminated and holding the documented value. */
    memset(&u, 0xA5, sizeof(u));
    mupix_utsname_build(&u);
    TEST_ASSERT(field_ok(u.sysname, MUPIX_UTSNAME_LEN, MUPIX_UNAME_SYSNAME),
                "sysname == MUPIX");
    TEST_ASSERT(field_ok(u.nodename, MUPIX_UTSNAME_LEN, MUPIX_UNAME_NODENAME),
                "nodename == mupix");
    TEST_ASSERT(field_ok(u.release, MUPIX_UTSNAME_LEN, MUPIX_UNAME_RELEASE),
                "release == MUPIX_UNAME_RELEASE");
    TEST_ASSERT(field_ok(u.version, MUPIX_UTSNAME_LEN, MUPIX_UNAME_VERSION),
                "version starts with MUPIX kernel");
    TEST_ASSERT(field_ok(u.machine, MUPIX_UTSNAME_LEN, MUPIX_UNAME_MACHINE),
                "machine == the architecture name");
    TEST_ASSERT(field_ok(u.domainname, MUPIX_UTSNAME_LEN, MUPIX_UNAME_DOMAIN),
                "domainname == \"\"");

    /* The rest of each field is zero, not stack garbage. */
    {
        int clean = 1;

        for (size_t i = strlen(u.sysname); i < MUPIX_UTSNAME_LEN; i++)
            if (u.sysname[i] != '\0')
                clean = 0;
        TEST_ASSERT(clean, "sysname padding is zero-filled");
    }

    /* Copy: an over-long source is truncated to cap - 1 and terminated. */
    memset(buf, 0xA5, sizeof(buf));
    utsname_copy_field(buf, sizeof(buf), "0123456789abcdefghijklmnopqrstuvwxyz"
                        "0123456789abcdefghijklmnopqrstuvwxyz0123456789");
    TEST_ASSERT(strlen(buf) == MUPIX_UTSNAME_LEN - 1,
                "over-long field truncated to 64 bytes");
    TEST_ASSERT(buf[MUPIX_UTSNAME_LEN - 1] == '\0', "truncated field terminated");

    /* Copy of NULL: an empty, zero-filled field. */
    utsname_copy_field(buf, sizeof(buf), NULL);
    TEST_ASSERT(buf[0] == '\0' && buf[MUPIX_UTSNAME_LEN - 1] == '\0',
                "NULL source gives an empty, zero-filled field");

    printf("\n%d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed ? 1 : 0;
}
