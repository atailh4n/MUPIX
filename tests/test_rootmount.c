// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side tests for init's root/usb boot-argument decisions (B6).
 *
 * Compiles the REAL user/init/rootmount.c with ROOTMOUNT_HOST_TEST (the
 * runtime state machine needs the live block/fs servers and is exercised in
 * QEMU) and checks parsing, B8 defaults, serial/GUID/PARTUUID formatting and
 * selector matching.
 */

#include <stdio.h>
#include <string.h>

#include "rootmount.h"

static int tests_passed = 0;
static int tests_failed = 0;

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

#define TEST_ASSERT(cond, msg) TEST_ASSERT_EQ((cond) ? 1 : 0, 1, msg)

static void parse(rootmount_t *rm, const char *const *args, int n)
{
    char *argv[16];

    for (int i = 0; i < n && i < 16; i++)
        argv[i] = (char *)args[i];
    rootmount_parse(rm, n, argv);
    rootmount_defaults(rm);
}

static void test_root_forms(void)
{
    rootmount_t rm;

    printf("\n=== Test: root= forms ===\n");

    parse(&rm, (const char *const[]){ "init" }, 1);
    TEST_ASSERT_EQ(rm.root.kind, RM_ROOT_RAMFS, "no root= is ramfs");
    TEST_ASSERT(!rm.root.given, "root not given");
    TEST_ASSERT_EQ(rm.rootdelay, 5, "default rootdelay is 5");

    parse(&rm, (const char *const[]){ "init", "root=ramfs" }, 2);
    TEST_ASSERT_EQ(rm.root.kind, RM_ROOT_RAMFS, "root=ramfs");
    TEST_ASSERT(rm.root.given, "root given");

    parse(&rm, (const char *const[]){ "init", "root=" }, 2);
    TEST_ASSERT_EQ(rm.root.kind, RM_ROOT_RAMFS, "root= empty is ramfs");

    parse(&rm, (const char *const[]){ "init", "root=UUID=ABCD-1234" }, 2);
    TEST_ASSERT_EQ(rm.root.kind, RM_ROOT_UUID, "root=UUID");
    TEST_ASSERT(strcmp(rm.root.value, "ABCD-1234") == 0, "UUID value");

    parse(&rm, (const char *const[]){ "init", "root=PARTUUID=deadbeef-01" }, 2);
    TEST_ASSERT_EQ(rm.root.kind, RM_ROOT_PARTUUID, "root=PARTUUID");
    TEST_ASSERT(strcmp(rm.root.value, "deadbeef-01") == 0, "PARTUUID value");

    parse(&rm, (const char *const[]){ "init", "root=/dev/vda1" }, 2);
    TEST_ASSERT_EQ(rm.root.kind, RM_ROOT_DEV, "root=/dev");
    TEST_ASSERT(strcmp(rm.root.value, "vda1") == 0, "/dev prefix stripped");

    parse(&rm, (const char *const[]){ "init", "root=dev=vda1" }, 2);
    TEST_ASSERT_EQ(rm.root.kind, RM_ROOT_BAD, "retired dev= form rejected");

    parse(&rm, (const char *const[]){ "init", "root=UUID=AAAA-1111",
                                     "root=UUID=BBBB-2222" }, 3);
    TEST_ASSERT(strcmp(rm.root.value, "BBBB-2222") == 0,
                "last root= wins");

    parse(&rm, (const char *const[]){ "init", "quiet", "root=UUID=X-1",
                                     "opt=a=b" }, 4);
    TEST_ASSERT_EQ(rm.root.kind, RM_ROOT_UUID, "unknown keys ignored");
}

static void test_flags(void)
{
    rootmount_t rm;
    rm_flags_t f;

    printf("\n=== Test: rootflags/usrflags ===\n");

    parse(&rm, (const char *const[]){ "init", "root=UUID=X-1" }, 2);
    TEST_ASSERT_EQ(rm.root_flags.mount_flags, MS_RDONLY | MS_NOSUID,
                   "disk root defaults to ro,nosuid");

    parse(&rm, (const char *const[]){ "init", "root=UUID=X-1", "rootflags=rw" }, 3);
    TEST_ASSERT_EQ(rm.root_flags.mount_flags, MS_NOSUID,
                   "explicit rw clears the default ro");

    parse(&rm, (const char *const[]){ "init", "root=ramfs",
                                     "rootflags=ro" }, 3);
    TEST_ASSERT_EQ(rm.root_flags.mount_flags, MS_NOSUID,
                   "rootflags not applied on ramfs");
    TEST_ASSERT(rm.root_flags_ignored, "ramfs rootflags are flagged ignored");

    memset(&f, 0, sizeof(f));
    f.fmask = 0133;
    f.dmask = 0022;
    rm_parse_flags("ro,noexec,uid=7,gid=8,fmask=0111,dmask=0755", &f);
    TEST_ASSERT(!f.bad, "valid flag list accepted");
    TEST_ASSERT((f.mount_flags & MS_RDONLY) != 0, "ro parsed");
    TEST_ASSERT((f.mount_flags & MS_NOEXEC) != 0, "noexec parsed");
    TEST_ASSERT((f.mount_flags & MS_NOSUID) == 0, "nosuid not implied by parse");
    TEST_ASSERT_EQ(f.uid, 7, "uid parsed");
    TEST_ASSERT_EQ(f.gid, 8, "gid parsed");
    TEST_ASSERT_EQ(f.fmask, 0111, "fmask octal parsed");
    TEST_ASSERT_EQ(f.dmask, 0755, "dmask octal parsed");

    f.fmask = 0133;
    f.dmask = 0022;
    rm_parse_flags("ro,bogus", &f);
    TEST_ASSERT(f.bad, "unknown flag marks the set bad");

    f.fmask = 0133;
    f.dmask = 0022;
    rm_parse_flags("uid=nope", &f);
    TEST_ASSERT(f.bad, "non-numeric uid marks the set bad");

    f.fmask = 0133;
    f.dmask = 0022;
    rm_parse_flags("fmask=999", &f);
    TEST_ASSERT(f.bad, "non-octal fmask marks the set bad");

    f.fmask = 0133;
    f.dmask = 0022;
    rm_parse_flags("", &f);
    TEST_ASSERT(!f.bad && f.given, "empty flag list is a no-op");

    parse(&rm, (const char *const[]){ "init", "usr=UUID=X-1" }, 2);
    TEST_ASSERT_EQ(rm.usr_flags.mount_flags, MS_RDONLY | MS_NOSUID,
                   "usr defaults to ro,nosuid");
    TEST_ASSERT_EQ(rm.usr_flags.fmask, 0133, "usr fmask default");
    TEST_ASSERT_EQ(rm.usr_flags.dmask, 0022, "usr dmask default");
}

static void test_rootdelay(void)
{
    rootmount_t rm;

    printf("\n=== Test: rootdelay ===\n");
    parse(&rm, (const char *const[]){ "init", "rootdelay=9" }, 2);
    TEST_ASSERT_EQ(rm.rootdelay, 9, "rootdelay parsed");
    parse(&rm, (const char *const[]){ "init", "rootdelay=99" }, 2);
    TEST_ASSERT_EQ(rm.rootdelay, 30, "rootdelay clamped to 30");
    parse(&rm, (const char *const[]){ "init", "rootdelay=0" }, 2);
    TEST_ASSERT_EQ(rm.rootdelay, 0, "rootdelay 0 accepted");
    parse(&rm, (const char *const[]){ "init", "rootdelay=abc" }, 2);
    TEST_ASSERT_EQ(rm.rootdelay, 5, "invalid rootdelay keeps the default");
}

static void test_formatting(void)
{
    fs_volume_rep_t rep;
    char text[64];

    printf("\n=== Test: serial, GUID and PARTUUID text ===\n");

    rm_serial_text(0x12345678u, text);
    TEST_ASSERT(strcmp(text, "1234-5678") == 0, "serial text is XXXX-XXXX");

    const uint8_t guid[16] = { 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10,
                               0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
                               0x18, 0x19 };
    TEST_ASSERT_EQ(rm_guid_text(guid, text, sizeof(text)), 36,
                   "GUID text length");
    TEST_ASSERT(strcmp(text, "0d0c0b0a-0f0e-1110-1213-141516171819") == 0,
                "GUID mixed-endian text");
    TEST_ASSERT(rm_guid_text(guid, text, 36) < 0, "short buffer rejected");

    memset(&rep, 0, sizeof(rep));
    memcpy(rep.part_guid, guid, 16);
    TEST_ASSERT(rm_partuuid_text(&rep, text, sizeof(text)) == 36 &&
                    strcmp(text, "0d0c0b0a-0f0e-1110-1213-141516171819") == 0,
                "GPT PARTUUID is the unique GUID");

    memset(&rep, 0, sizeof(rep));
    rep.disk_signature = 0xDEADBEEFu;
    rep.part_index = 3;
    TEST_ASSERT(rm_partuuid_text(&rep, text, sizeof(text)) == 11 &&
                    strcmp(text, "deadbeef-03") == 0,
                "MBR PARTUUID is signature-slot");

    memset(&rep, 0, sizeof(rep));
    TEST_ASSERT(rm_partuuid_text(&rep, text, sizeof(text)) < 0,
                "no identity has no PARTUUID");
}

static void test_matching(void)
{
    rm_root_spec_t spec;
    fs_volume_rep_t rep;

    printf("\n=== Test: selector matching ===\n");

    memset(&rep, 0, sizeof(rep));
    rep.volume_id = 0xABCD1234u;

    memset(&spec, 0, sizeof(spec));
    spec.kind = RM_ROOT_UUID;
    strcpy(spec.value, "abcd-1234");
    TEST_ASSERT(rootmount_matches(&spec, "vda1", &rep),
                "UUID match is case-insensitive");
    strcpy(spec.value, "abcd-1235");
    TEST_ASSERT(!rootmount_matches(&spec, "vda1", &rep), "wrong UUID no match");

    spec.kind = RM_ROOT_DEV;
    strcpy(spec.value, "vda1");
    TEST_ASSERT(rootmount_matches(&spec, "vda1", &rep), "/dev name match");
    TEST_ASSERT(!rootmount_matches(&spec, "vda2", &rep),
                "/dev name mismatch");

    memset(&rep, 0, sizeof(rep));
    rep.disk_signature = 0xDEADBEEFu;
    rep.part_index = 1;
    spec.kind = RM_ROOT_PARTUUID;
    strcpy(spec.value, "DEADBEEF-01");
    TEST_ASSERT(rootmount_matches(&spec, "vda1", &rep),
                "MBR PARTUUID match");
    strcpy(spec.value, "deadbeef-02");
    TEST_ASSERT(!rootmount_matches(&spec, "vda1", &rep),
                "MBR PARTUUID slot mismatch");

    spec.kind = RM_ROOT_RAMFS;
    TEST_ASSERT(!rootmount_matches(&spec, "vda1", &rep),
                "ramfs matches no device");
}

int main(void)
{
    printf("init root selection tests (plan 0.10-03 B6)\n");
    test_root_forms();
    test_flags();
    test_rootdelay();
    test_formatting();
    test_matching();
    printf("\n=======================\n");
    printf("Results: %d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed == 0 ? 0 : 1;
}
